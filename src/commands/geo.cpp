// Geo: GEOADD, GEOPOS, GEODIST, GEOHASH, GEOSEARCH, GEORADIUS, ...

#include "helpers.h"
#include "../storage/geohash.h"
#include "handlers.h"

namespace commands {

// ---------------------------------------------------------------------------------
// Geo: GEOADD, GEOPOS, GEODIST, GEOHASH, GEOSEARCH, GEOSEARCHSTORE, GEORADIUS,
// GEORADIUSBYMEMBER and their _RO forms. A geo set is a sorted set whose scores are
// 52-bit geohashes (storage/geohash.h). Ported from Redis's geo.c: the same checks in
// the same order, the same replies, and results in the same order.
// ---------------------------------------------------------------------------------

namespace geo = storage::geo;

// "%f", as Redis's error replies print coordinates.
std::string printf_double(double value) {
    char buffer[400];
    std::snprintf(buffer, sizeof(buffer), "%f", value);
    return buffer;
}

// GEOADD's longitude latitude pair (Redis's extractLongLatOrReply()). "" or the error.
std::string parse_long_lat(const std::string& longitude, const std::string& latitude, double* xy) {
    if (!parse_score(longitude, xy[0]) || !parse_score(latitude, xy[1])) return not_float_error;
    if (xy[0] < geo::long_min || xy[0] > geo::long_max || xy[1] < geo::lat_min || xy[1] > geo::lat_max) {
        return "-ERR invalid longitude,latitude pair " + printf_double(xy[0]) + "," + printf_double(xy[1]) + "\r\n";
    }
    return "";
}

// M, KM, FT or MI (any case) as meters per unit; -1 for anything else.
double parse_unit(const std::string& text) {
    const std::string unit = lower_ascii(text.substr(0, text.find('\0')));// Redis compares C strings
    if (unit == "m") return 1;
    if (unit == "km") return 1000;
    if (unit == "ft") return 0.3048;
    if (unit == "mi") return 1609.34;
    return -1;
}
constexpr const char* unit_error = "-ERR unsupported unit provided. please use M, KM, FT, MI\r\n";

// Redis's fixedpoint_d2string(d, 4): distances always have 4 decimals ("166.2742").
std::string distance_reply(double distance) {
    std::string text;
    if (distance == 0) {
        text = "0.0000";
    } else {
        const long long scaled = std::llrint(distance * 10000.0);
        unsigned long long value = scaled < 0 ? 0ULL - static_cast<unsigned long long>(scaled) : static_cast<unsigned long long>(scaled);
        char buffer[64];
        std::snprintf(buffer, sizeof(buffer), "%s%llu.%04llu", scaled < 0 ? "-" : "", value / 10000, value % 10000);
        text = buffer;
    }
    return protocol::encode_bulk_string(text);
}

// The position of a member, or false if it is not there.
bool member_position(const SortedSet& zset, const std::string& member, double* xy) {
    const ZNode* node = zset.find(member);
    return node != nullptr && geo::decode_score(node->score, xy);
}

// GEOADD key [NX|XX] [CH] longitude latitude member [...]: ZADD with geohash scores.
std::string geoadd_command(const std::string& name, const std::vector<std::string>& arguments,
                           storage::Database& database) {
    (void)name;
    bool nx = false;
    bool xx = false;
    std::size_t first = 2;// the first longitude
    for (; first < arguments.size(); first++) {
        const std::string option = lower_ascii(arguments[first].substr(0, arguments[first].find('\0')));
        if (option == "nx") nx = true;
        else if (option == "xx") xx = true;
        else if (option != "ch") break;
    }
    if ((arguments.size() - first) % 3 || (xx && nx)) return syntax_error;

    std::vector<std::string> zadd(arguments.begin(), arguments.begin() + static_cast<std::ptrdiff_t>(first));
    zadd[0] = "zadd";
    for (std::size_t i = first; i < arguments.size(); i += 3) {
        double xy[2];
        const std::string error = parse_long_lat(arguments[i], arguments[i + 1], xy);
        if (!error.empty()) return error;
        geo::HashBits hash;
        geo::encode_wgs84(xy[0], xy[1], geo::step_max, hash);
        zadd.push_back(std::to_string(geo::align_52_bits(hash)));
        zadd.push_back(arguments[i + 2]);
    }
    return zadd_command("ZADD", zadd, database);
}

// GEOPOS key member [...]: [longitude, latitude] or nil for each.
std::string geopos_command(const std::string& name, const std::vector<std::string>& arguments,
                           storage::Database& database) {
    (void)name;
    bool wrong_type = false;
    const SortedSet* zset = find_value<SortedSet>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    std::vector<std::string> items;
    for (std::size_t i = 2; i < arguments.size(); i++) {
        double xy[2];
        if (zset == nullptr || !member_position(*zset, arguments[i], xy)) {
            items.push_back("*-1\r\n");
        } else {
            items.push_back(protocol::encode_array({score_reply(xy[0]), score_reply(xy[1])}));
        }
    }
    return protocol::encode_array(items);
}

// GEODIST key member1 member2 [M|KM|FT|MI]: nil if either is missing.
std::string geodist_command(const std::string& name, const std::vector<std::string>& arguments,
                            storage::Database& database) {
    (void)name;
    double to_meter = 1;
    if (arguments.size() == 5) {
        to_meter = parse_unit(arguments[4]);
        if (to_meter < 0) return unit_error;
    } else if (arguments.size() > 5) {
        return syntax_error;
    }
    bool wrong_type = false;
    const SortedSet* zset = find_value<SortedSet>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    double a[2];
    double b[2];
    if (zset == nullptr || !member_position(*zset, arguments[2], a) || !member_position(*zset, arguments[3], b)) {
        return "$-1\r\n";
    }
    return distance_reply(geo::distance(a[0], a[1], b[0], b[1]) / to_meter);
}

// GEOHASH key member [...]: the standard 11-character geohash (re-encoded with the usual
// -90..90 latitude range), or nil.
std::string geohash_command(const std::string& name, const std::vector<std::string>& arguments,
                            storage::Database& database) {
    (void)name;
    static const char alphabet[] = "0123456789bcdefghjkmnpqrstuvwxyz";
    bool wrong_type = false;
    const SortedSet* zset = find_value<SortedSet>(database, arguments[1], wrong_type);
    if (wrong_type) return wrong_type_error;
    std::vector<std::string> items;
    for (std::size_t i = 2; i < arguments.size(); i++) {
        double xy[2];
        if (zset == nullptr || !member_position(*zset, arguments[i], xy)) {
            items.push_back("$-1\r\n");
            continue;
        }
        const geo::Range long_range{-180, 180};
        const geo::Range lat_range{-90, 90};
        geo::HashBits hash;
        geo::encode(long_range, lat_range, xy[0], xy[1], 26, hash);
        std::string text(11, '0');// the 11th character: 52 bits give only 10, Redis adds a 0
        for (int c = 0; c < 10; c++) text[c] = alphabet[(hash.bits >> (52 - ((c + 1) * 5))) & 0x1f];
        items.push_back(protocol::encode_bulk_string(text));
    }
    return protocol::encode_array(items);
}

/*
A search result. The same layout as Redis's geoPoint (4 doubles and a pointer, 40 bytes):
Redis sorts with the C library's qsort(), which is not stable, and how it orders equal
distances depends on the element size, so this calls the same qsort() on the same size.
*/
struct GeoPoint {
    double longitude;
    double latitude;
    double dist;
    double score;
    const std::string* member;
};
static_assert(sizeof(GeoPoint) == 40);

int geo_ascending(const void* a, const void* b) {
    const double x = static_cast<const GeoPoint*>(a)->dist;
    const double y = static_cast<const GeoPoint*>(b)->dist;
    return x > y ? 1 : x == y ? 0 : -1;
}

int geo_descending(const void* a, const void* b) { return -geo_ascending(a, b); }

/*
Redis's pqsort(): a quicksort (BSD's, with Bentley-McIlroy 3-way partitioning) that only
sorts the parts that hold positions left..right, used when COUNT keeps the first N of
many results. Ported on whole elements, with the same pivots and swaps, so equal
distances end up in the same order as in Redis.
*/
void partial_sort(GeoPoint* a, std::size_t n, int (*compare)(const void*, const void*),
                  const GeoPoint* left, const GeoPoint* right) {
    const auto cmp = [&](const GeoPoint* x, const GeoPoint* y) { return compare(x, y); };
    const auto med3 = [&](GeoPoint* x, GeoPoint* y, GeoPoint* z) {
        return cmp(x, y) < 0 ? (cmp(y, z) < 0 ? y : (cmp(x, z) < 0 ? z : x))
                             : (cmp(y, z) > 0 ? y : (cmp(x, z) < 0 ? x : z));
    };
    const auto vecswap = [](GeoPoint* x, GeoPoint* y, std::ptrdiff_t count) {
        for (std::ptrdiff_t i = 0; i < count; i++) std::swap(x[i], y[i]);
    };
    for (;;) {
        if (n < 7) {// insertion sort
            for (GeoPoint* pm = a + 1; pm < a + n; pm++) {
                for (GeoPoint* pl = pm; pl > a && cmp(pl - 1, pl) > 0; pl--) std::swap(*pl, *(pl - 1));
            }
            return;
        }
        GeoPoint* pm = a + n / 2;
        if (n > 7) {
            GeoPoint* pl = a;
            GeoPoint* pn = a + (n - 1);
            if (n > 40) {
                const std::size_t d = n / 8;
                pl = med3(pl, pl + d, pl + 2 * d);
                pm = med3(pm - d, pm, pm + d);
                pn = med3(pn - 2 * d, pn - d, pn);
            }
            pm = med3(pl, pm, pn);
        }
        std::swap(*a, *pm);
        GeoPoint* pa = a + 1;
        GeoPoint* pb = a + 1;
        GeoPoint* pc = a + (n - 1);
        GeoPoint* pd = a + (n - 1);
        for (;;) {
            int result;
            while (pb <= pc && (result = cmp(pb, a)) <= 0) {
                if (result == 0) { std::swap(*pa, *pb); pa++; }
                pb++;
            }
            while (pb <= pc && (result = cmp(pc, a)) >= 0) {
                if (result == 0) { std::swap(*pc, *pd); pd--; }
                pc--;
            }
            if (pb > pc) break;
            std::swap(*pb, *pc);
            pb++;
            pc--;
        }
        GeoPoint* pn = a + n;
        std::ptrdiff_t r = std::min(pa - a, pb - pa);
        vecswap(a, pb - r, r);
        r = std::min(pd - pc, pn - pd - 1);
        vecswap(pb, pn - r, r);
        // Sort a part only if it holds a position in left..right.
        const auto needed = [&](const GeoPoint* first, std::ptrdiff_t count) {
            return !(right < first || left >= first + count);
        };
        if ((r = pb - pa) > 1 && needed(a, r)) partial_sort(a, static_cast<std::size_t>(r), compare, left, right);
        if ((r = pd - pc) > 1) {
            a = pn - r;
            n = static_cast<std::size_t>(r);
            if (needed(a, r)) continue;
        }
        return;
    }
}

/*
Adds the members of `zset` with scores in [min, max) that are inside the shape, in
sorted set order. Stops once `limit` (non-zero) results are collected (COUNT ... ANY).
*/
void points_in_range(const SortedSet& zset, double min, double max, geo::Shape& shape,
                     std::vector<GeoPoint>& points, std::size_t limit) {
    const SortedSet::ScoreRange range{min, max, false, true};
    for (const ZNode* node = zset.nth_in_range(range, 0); node != nullptr; node = node->next()) {
        if (!SortedSet::below_max(node->score, range)) break;
        double xy[2];
        double dist = 0;
        bool inside = geo::decode_score(node->score, xy);
        if (inside && shape.type == geo::ShapeType::circle) {
            dist = geo::distance(shape.xy[0], shape.xy[1], xy[0], xy[1]);
            inside = !(dist > shape.radius * shape.conversion);// as Redis: a NaN distance counts as inside
        } else if (inside) {
            inside = geo::in_rectangle(shape.width * shape.conversion, shape.height * shape.conversion,
                                       shape.xy[0], shape.xy[1], xy[0], xy[1], dist);
        }
        if (inside) points.push_back(GeoPoint{xy[0], xy[1], dist, node->score, &node->member});
        if (!points.empty() && limit && points.size() >= limit) break;
    }
}

// The center box and its 8 neighbours, in Redis's order, skipping zeroed ones and a
// box equal to the one searched just before (huge radii make neighbours repeat).
void points_in_area(const SortedSet& zset, const geo::SearchArea& area, geo::Shape& shape,
                    std::vector<GeoPoint>& points, std::size_t limit) {
    const geo::HashBits boxes[9] = {area.hash, area.neighbors.north, area.neighbors.south, area.neighbors.east,
                                    area.neighbors.west, area.neighbors.north_east, area.neighbors.north_west,
                                    area.neighbors.south_east, area.neighbors.south_west};
    int last = 0;
    for (int i = 0; i < 9; i++) {
        if (geo::is_zero(boxes[i])) continue;
        if (last && boxes[i].bits == boxes[last].bits && boxes[i].step == boxes[last].step) continue;
        if (!points.empty() && limit && points.size() >= limit) break;
        geo::HashBits next = boxes[i];
        next.bits++;
        points_in_range(zset, static_cast<double>(geo::align_52_bits(boxes[i])),
                        static_cast<double>(geo::align_52_bits(next)), shape, points, limit);
        last = i;
    }
}

enum GeoFlags { radius_coords = 1, radius_member = 2, no_store = 4, geosearch = 8, geosearch_store = 16 };

/*
Redis's georadiusGeneric(), behind GEORADIUS[_RO], GEORADIUSBYMEMBER[_RO], GEOSEARCH and
GEOSEARCHSTORE. GEORADIUS and GEORADIUSBYMEMBER are read commands that may STORE: when
they do, they log themselves to the AOF (Database::log_instead), so a plain GEORADIUS
adds nothing to it.
*/
std::string georadius_generic(const std::vector<std::string>& arguments, storage::Database& database,
                              std::size_t source_index, int flags) {
    const std::string* store_key = nullptr;
    bool store_dist = false;
    bool wrong_type = false;
    const SortedSet* zset = find_value<SortedSet>(database, arguments[source_index], wrong_type);
    if (wrong_type) return wrong_type_error;

    std::size_t base = 0;
    geo::Shape shape;
    std::string error;
    const auto parse_distance = [&](std::size_t at) {
        double radius = 0;
        if (!parse_score(arguments[at], radius)) return std::string("-ERR need numeric radius\r\n");
        if (radius < 0) return std::string("-ERR radius cannot be negative\r\n");
        shape.radius = radius;
        const double to_meters = parse_unit(arguments[at + 1]);
        if (to_meters < 0) return std::string(unit_error);
        shape.conversion = to_meters;
        return std::string();
    };
    if (flags & radius_coords) {
        base = 6;
        shape.type = geo::ShapeType::circle;
        if (!(error = parse_long_lat(arguments[2], arguments[3], shape.xy)).empty()) return error;
        if (!(error = parse_distance(4)).empty()) return error;
    } else if ((flags & radius_member) && zset == nullptr) {
        base = 5;// no source key: parse the options, then reply as for an empty result
    } else if (flags & radius_member) {
        base = 5;
        shape.type = geo::ShapeType::circle;
        if (!member_position(*zset, arguments[2], shape.xy)) return "-ERR could not decode requested zset member\r\n";
        if (!(error = parse_distance(3)).empty()) return error;
    } else {
        base = 2;
        if (flags & geosearch_store) {
            base = 3;
            store_key = &arguments[1];
        }
    }

    bool with_dist = false, with_hash = false, with_coords = false;
    bool from_member = false, from_location = false, by_radius = false, by_box = false;
    enum { sort_none, sort_ascending, sort_descending } sort = sort_none;
    bool any = false;
    std::int64_t count = 0;
    const std::size_t remaining = arguments.size() > base ? arguments.size() - base : 0;
    for (std::size_t i = 0; i < remaining; i++) {
        const std::string option = lower_ascii(arguments[base + i].substr(0, arguments[base + i].find('\0')));
        if (option == "withdist") with_dist = true;
        else if (option == "withhash") with_hash = true;
        else if (option == "withcoord") with_coords = true;
        else if (option == "any") any = true;
        else if (option == "asc") sort = sort_ascending;
        else if (option == "desc") sort = sort_descending;
        else if (option == "count" && i + 1 < remaining) {
            if (!parse_integer(arguments[base + i + 1], count)) return not_integer_error;
            if (count <= 0) return "-ERR COUNT must be > 0\r\n";
            i++;
        } else if ((option == "store" || option == "storedist") && i + 1 < remaining &&
                   !(flags & no_store) && !(flags & geosearch)) {
            store_key = &arguments[base + i + 1];
            store_dist = option == "storedist";
            i++;
        } else if (option == "storedist" && (flags & geosearch) && (flags & geosearch_store)) {
            store_dist = true;
        } else if (option == "frommember" && i + 1 < remaining && (flags & geosearch) && !from_location) {
            if (zset != nullptr && !member_position(*zset, arguments[base + i + 1], shape.xy)) {
                return "-ERR could not decode requested zset member\r\n";
            }
            from_member = true;
            i++;
        } else if (option == "fromlonlat" && i + 2 < remaining && (flags & geosearch) && !from_member) {
            if (!(error = parse_long_lat(arguments[base + i + 1], arguments[base + i + 2], shape.xy)).empty()) return error;
            from_location = true;
            i += 2;
        } else if (option == "byradius" && i + 2 < remaining && (flags & geosearch) && !by_box) {
            if (!(error = parse_distance(base + i + 1)).empty()) return error;
            shape.type = geo::ShapeType::circle;
            by_radius = true;
            i += 2;
        } else if (option == "bybox" && i + 3 < remaining && (flags & geosearch) && !by_radius) {
            double width = 0, height = 0;
            if (!parse_score(arguments[base + i + 1], width)) return "-ERR need numeric width\r\n";
            if (!parse_score(arguments[base + i + 2], height)) return "-ERR need numeric height\r\n";
            if (height < 0 || width < 0) return "-ERR height or width cannot be negative\r\n";
            const double to_meters = parse_unit(arguments[base + i + 3]);
            if (to_meters < 0) return unit_error;
            shape.width = width;
            shape.height = height;
            shape.conversion = to_meters;
            shape.type = geo::ShapeType::rectangle;
            by_box = true;
            i += 3;
        } else {
            return syntax_error;
        }
    }

    if (store_key && (with_dist || with_hash || with_coords)) {
        return std::string("-ERR ") + ((flags & geosearch_store) ? "GEOSEARCHSTORE" : "STORE option in GEORADIUS") +
               " is not compatible with WITHDIST, WITHHASH and WITHCOORD options\r\n";
    }
    if ((flags & geosearch) && !(from_member || from_location)) {
        return "-ERR exactly one of FROMMEMBER or FROMLONLAT can be specified for " + arguments[0] + "\r\n";
    }
    if ((flags & geosearch) && !(by_radius || by_box)) {
        return "-ERR exactly one of BYRADIUS and BYBOX can be specified for " + arguments[0] + "\r\n";
    }
    if (any && !count) return "-ERR the ANY argument requires COUNT argument\r\n";

    // A STORE from GEORADIUS / GEORADIUSBYMEMBER logs the command (see above).
    const auto log_store = [&] {
        if (!(flags & geosearch) && !database.loading) database.log_instead.push_back(arguments);
    };
    if (zset == nullptr) {
        if (store_key) {
            if (database.erase_live(*store_key)) log_store();
            return ":0\r\n";
        }
        return "*0\r\n";
    }

    if (count != 0 && sort == sort_none && !any) sort = sort_ascending;// COUNT means the nearest ones

    const geo::SearchArea area = geo::areas_for_shape(shape);
    std::vector<GeoPoint> points;
    points_in_area(*zset, area, shape, points, any ? static_cast<std::size_t>(count) : 0);
    if (points.empty() && store_key == nullptr) return "*0\r\n";

    const std::size_t total = points.size();
    const std::size_t returned = (count == 0 || total < static_cast<std::size_t>(count)) ? total : static_cast<std::size_t>(count);
    if (sort != sort_none && total > 0) {// (qsort() must not get the null data() of an empty vector)
        int (*compare)(const void*, const void*) = sort == sort_ascending ? geo_ascending : geo_descending;
        if (returned == total) {
            std::qsort(points.data(), total, sizeof(GeoPoint), compare);
        } else {
            partial_sort(points.data(), total, compare, points.data(), points.data() + (returned - 1));
        }
    }

    if (store_key == nullptr) {
        const int options = with_dist + with_coords + with_hash;
        std::vector<std::string> items;
        for (std::size_t i = 0; i < returned; i++) {
            GeoPoint& point = points[i];
            point.dist /= shape.conversion;
            std::vector<std::string> parts{protocol::encode_bulk_string(*point.member)};
            if (with_dist) parts.push_back(distance_reply(point.dist));
            if (with_hash) parts.push_back(protocol::encode_integer(geo::x86_truncate(point.score)));
            if (with_coords) parts.push_back(protocol::encode_array({score_reply(point.longitude), score_reply(point.latitude)}));
            items.push_back(options ? protocol::encode_array(parts) : parts[0]);
        }
        return protocol::encode_array(items);
    }

    if (returned == 0) {
        if (database.erase_live(*store_key)) log_store();
        return ":0\r\n";
    }
    SortedSet result;
    for (std::size_t i = 0; i < returned; i++) {
        GeoPoint& point = points[i];
        point.dist /= shape.conversion;
        result.insert(*point.member, store_dist ? point.dist : point.score);
    }
    store_value(database, *store_key, std::move(result));// the members are copied before this frees the source
    log_store();
    return protocol::encode_integer(static_cast<std::int64_t>(returned));
}

std::string georadius_command(const std::string& name, const std::vector<std::string>& arguments,
                              storage::Database& database) {
    if (name == "GEOSEARCH") return georadius_generic(arguments, database, 1, geosearch);
    if (name == "GEOSEARCHSTORE") return georadius_generic(arguments, database, 2, geosearch | geosearch_store);
    const int by = name.starts_with("GEORADIUSBYMEMBER") ? radius_member : radius_coords;
    return georadius_generic(arguments, database, 1, by | (name.ends_with("_RO") ? no_store : 0));
}


}  // namespace commands
