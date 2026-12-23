#pragma once

/*
Geohash math for the GEO commands, ported from Redis's geohash.c and geohash_helper.c
(BSD licensed, by Salvatore Sanfilippo, Matt Stancliff and others) with the same
floating-point steps in the same order, so positions, distances and search areas come
out bit for bit as in Redis.

A position is stored as the score of a sorted set member: a 52-bit number that
interleaves 26 bits of longitude (-180..180) with 26 bits of latitude
(-85.05112878..85.05112878, the limits of Web Mercator).
*/

#include <cmath>
#include <cstdint>

namespace storage::geo {

constexpr int step_max = 26;// 26 * 2 = 52 bits
constexpr double lat_min = -85.05112878;
constexpr double lat_max = 85.05112878;
constexpr double long_min = -180;
constexpr double long_max = 180;

struct HashBits {
    std::uint64_t bits = 0;
    std::uint8_t step = 0;
};
inline bool is_zero(const HashBits& hash) { return !hash.bits && !hash.step; }

struct Range {
    double min = 0;
    double max = 0;
};

struct Area {
    HashBits hash;
    Range longitude;
    Range latitude;
};

struct Neighbors {
    HashBits north, east, west, south, north_east, south_east, north_west, south_west;
};

enum class ShapeType { circle = 1, rectangle = 2 };

struct Shape {
    ShapeType type = ShapeType::circle;
    double xy[2] = {0, 0};// center: longitude, latitude
    double conversion = 0;// meters per unit (km: 1000)
    double bounds[4] = {0, 0, 0, 0};// min longitude, min latitude, max longitude, max latitude
    double radius = 0;// circle
    double height = 0;// rectangle
    double width = 0;
};

// The 9 boxes that cover a search: the center box and its 8 neighbours (some zeroed).
struct SearchArea {
    HashBits hash;
    Neighbors neighbors;
    Area area;
};

inline std::uint64_t interleave64(std::uint32_t xlo, std::uint32_t ylo) {
    static const std::uint64_t B[] = {0x5555555555555555ULL, 0x3333333333333333ULL, 0x0F0F0F0F0F0F0F0FULL,
                                      0x00FF00FF00FF00FFULL, 0x0000FFFF0000FFFFULL};
    static const unsigned int S[] = {1, 2, 4, 8, 16};
    std::uint64_t x = xlo;
    std::uint64_t y = ylo;
    for (int i = 4; i >= 0; i--) {
        x = (x | (x << S[i])) & B[i];
        y = (y | (y << S[i])) & B[i];
    }
    return x | (y << 1);
}

inline std::uint64_t deinterleave64(std::uint64_t interleaved) {
    static const std::uint64_t B[] = {0x5555555555555555ULL, 0x3333333333333333ULL, 0x0F0F0F0F0F0F0F0FULL,
                                      0x00FF00FF00FF00FFULL, 0x0000FFFF0000FFFFULL, 0x00000000FFFFFFFFULL};
    static const unsigned int S[] = {0, 1, 2, 4, 8, 16};
    std::uint64_t x = interleaved;
    std::uint64_t y = interleaved >> 1;
    for (int i = 0; i <= 5; i++) {
        x = (x | (x >> S[i])) & B[i];
        y = (y | (y >> S[i])) & B[i];
    }
    return x | (y << 32);
}

inline void coordinate_ranges(Range& longitude, Range& latitude) {
    longitude = {long_min, long_max};
    latitude = {lat_min, lat_max};
}

// Redis's geohashEncode(). False outside the ranges.
inline bool encode(const Range& long_range, const Range& lat_range, double longitude, double latitude,
                   std::uint8_t step, HashBits& hash) {
    if (step > 32 || step == 0 || (!lat_range.max && !lat_range.min) || (!long_range.max && !long_range.min)) return false;
    if (longitude > long_max || longitude < long_min || latitude > lat_max || latitude < lat_min) return false;
    hash.bits = 0;
    hash.step = step;
    if (latitude < lat_range.min || latitude > lat_range.max || longitude < long_range.min || longitude > long_range.max) {
        return false;
    }
    double lat_offset = (latitude - lat_range.min) / (lat_range.max - lat_range.min);
    double long_offset = (longitude - long_range.min) / (long_range.max - long_range.min);
    lat_offset *= static_cast<double>(1ULL << step);
    long_offset *= static_cast<double>(1ULL << step);
    hash.bits = interleave64(static_cast<std::uint32_t>(lat_offset), static_cast<std::uint32_t>(long_offset));
    return true;
}

inline bool encode_wgs84(double longitude, double latitude, std::uint8_t step, HashBits& hash) {
    Range long_range, lat_range;
    coordinate_ranges(long_range, lat_range);
    return encode(long_range, lat_range, longitude, latitude, step, hash);
}

// Redis's geohashDecode(): the box a hash stands for.
inline bool decode(const Range& long_range, const Range& lat_range, const HashBits& hash, Area& area) {
    if (is_zero(hash) || (!lat_range.max && !lat_range.min) || (!long_range.max && !long_range.min)) return false;
    area.hash = hash;
    const std::uint8_t step = hash.step;
    const std::uint64_t separated = deinterleave64(hash.bits);// [LAT][LONG]
    const double lat_scale = lat_range.max - lat_range.min;
    const double long_scale = long_range.max - long_range.min;
    const std::uint32_t ilato = static_cast<std::uint32_t>(separated);
    const std::uint32_t ilono = static_cast<std::uint32_t>(separated >> 32);
    // As in C: ilato + 1 is computed in 32 bits (it can wrap), then made a double.
    area.latitude.min = lat_range.min + (ilato * 1.0 / static_cast<double>(1ULL << step)) * lat_scale;
    area.latitude.max = lat_range.min + (static_cast<std::uint32_t>(ilato + 1) * 1.0 / static_cast<double>(1ULL << step)) * lat_scale;
    area.longitude.min = long_range.min + (ilono * 1.0 / static_cast<double>(1ULL << step)) * long_scale;
    area.longitude.max = long_range.min + (static_cast<std::uint32_t>(ilono + 1) * 1.0 / static_cast<double>(1ULL << step)) * long_scale;
    return true;
}

// The center of a box, clamped to the valid ranges.
inline void area_center(const Area& area, double* xy) {
    xy[0] = (area.longitude.min + area.longitude.max) / 2;
    if (xy[0] > long_max) xy[0] = long_max;
    if (xy[0] < long_min) xy[0] = long_min;
    xy[1] = (area.latitude.min + area.latitude.max) / 2;
    if (xy[1] > lat_max) xy[1] = lat_max;
    if (xy[1] < lat_min) xy[1] = lat_min;
}

inline bool decode_to_long_lat(const HashBits& hash, double* xy) {
    Range long_range, lat_range;
    coordinate_ranges(long_range, lat_range);
    Area area;
    if (!decode(long_range, lat_range, hash, area)) return false;
    area_center(area, xy);
    return true;
}

/*
What C's (uint64_t) cast of a double does in Redis's x86-64 build, also for values the
C standard leaves undefined (negative, too big): Redis applies it to any sorted set
score, so a member added with ZADD instead of GEOADD decodes as it does there.
*/
inline std::int64_t x86_truncate(double value) {
    if (value >= -9223372036854775808.0 && value < 9223372036854775808.0) return static_cast<std::int64_t>(value);
    return INT64_MIN;// cvttsd2si's "integer indefinite" value (also for NaN)
}

inline std::uint64_t x86_to_uint64(double value) {
    if (value < 9223372036854775808.0) return static_cast<std::uint64_t>(x86_truncate(value));
    return static_cast<std::uint64_t>(x86_truncate(value - 9223372036854775808.0)) ^ (std::uint64_t{1} << 63);
}

// A sorted set score as a position (Redis's decodeGeohash()).
inline bool decode_score(double score, double* xy) {
    HashBits hash;
    hash.bits = x86_to_uint64(score);
    hash.step = step_max;
    return decode_to_long_lat(hash, xy);
}

inline void move_x(HashBits& hash, int d) {
    if (d == 0) return;
    std::uint64_t x = hash.bits & 0xaaaaaaaaaaaaaaaaULL;
    const std::uint64_t y = hash.bits & 0x5555555555555555ULL;
    const std::uint64_t zz = 0x5555555555555555ULL >> (64 - hash.step * 2);
    if (d > 0) {
        x = x + (zz + 1);
    } else {
        x = x | zz;
        x = x - (zz + 1);
    }
    x &= (0xaaaaaaaaaaaaaaaaULL >> (64 - hash.step * 2));
    hash.bits = x | y;
}

inline void move_y(HashBits& hash, int d) {
    if (d == 0) return;
    const std::uint64_t x = hash.bits & 0xaaaaaaaaaaaaaaaaULL;
    std::uint64_t y = hash.bits & 0x5555555555555555ULL;
    const std::uint64_t zz = 0xaaaaaaaaaaaaaaaaULL >> (64 - hash.step * 2);
    if (d > 0) {
        y = y + (zz + 1);
    } else {
        y = y | zz;
        y = y - (zz + 1);
    }
    y &= (0x5555555555555555ULL >> (64 - hash.step * 2));
    hash.bits = x | y;
}

inline Neighbors neighbors_of(const HashBits& hash) {
    Neighbors n{hash, hash, hash, hash, hash, hash, hash, hash};
    move_x(n.east, 1);
    move_x(n.west, -1);
    move_y(n.south, -1);
    move_y(n.north, 1);
    move_x(n.north_west, -1);
    move_y(n.north_west, 1);
    move_x(n.north_east, 1);
    move_y(n.north_east, 1);
    move_x(n.south_east, 1);
    move_y(n.south_east, -1);
    move_x(n.south_west, -1);
    move_y(n.south_west, -1);
    return n;
}

constexpr double d_r = M_PI / 180.0;
constexpr double earth_radius_in_meters = 6372797.560856;
constexpr double mercator_max = 20037726.37;

inline double deg_rad(double angle) { return angle * d_r; }
inline double rad_deg(double angle) { return angle / d_r; }

// Redis's geohashEstimateStepsByRadius(): how fine the 9 boxes must be.
inline int estimate_steps_by_radius(double range_meters, double lat) {
    if (range_meters == 0) return 26;
    int step = 1;
    while (range_meters < mercator_max) {
        range_meters *= 2;
        step++;
    }
    step -= 2;// make sure the range is included in most of the base cases
    if (lat > 66 || lat < -66) {// wider range towards the poles
        step--;
        if (lat > 80 || lat < -80) step--;
    }
    if (step < 1) step = 1;
    if (step > 26) step = 26;
    return step;
}

// Redis's geohashBoundingBox(): the box around a search shape, in degrees.
inline void bounding_box(Shape& shape) {
    const double longitude = shape.xy[0];
    const double latitude = shape.xy[1];
    const double height = shape.conversion * (shape.type == ShapeType::circle ? shape.radius : shape.height / 2);
    const double width = shape.conversion * (shape.type == ShapeType::circle ? shape.radius : shape.width / 2);
    const double lat_delta = rad_deg(height / earth_radius_in_meters);
    const double long_delta_top = rad_deg(width / earth_radius_in_meters / std::cos(deg_rad(latitude + lat_delta)));
    const double long_delta_bottom = rad_deg(width / earth_radius_in_meters / std::cos(deg_rad(latitude - lat_delta)));
    const bool southern_hemisphere = latitude < 0;
    shape.bounds[0] = southern_hemisphere ? longitude - long_delta_bottom : longitude - long_delta_top;
    shape.bounds[2] = southern_hemisphere ? longitude + long_delta_bottom : longitude + long_delta_top;
    shape.bounds[1] = latitude - lat_delta;
    shape.bounds[3] = latitude + lat_delta;
}

// Redis's geohashCalculateAreasByShapeWGS84(): the center box and its useful neighbours.
inline SearchArea areas_for_shape(Shape& shape) {
    bounding_box(shape);
    const double min_lon = shape.bounds[0];
    const double min_lat = shape.bounds[1];
    const double max_lon = shape.bounds[2];
    const double max_lat = shape.bounds[3];
    const double longitude = shape.xy[0];
    const double latitude = shape.xy[1];
    double radius_meters = shape.type == ShapeType::circle ? shape.radius
        : std::sqrt((shape.width / 2) * (shape.width / 2) + (shape.height / 2) * (shape.height / 2));
    radius_meters *= shape.conversion;

    int steps = estimate_steps_by_radius(radius_meters, latitude);
    Range long_range, lat_range;
    coordinate_ranges(long_range, lat_range);
    HashBits hash;
    Area area;
    encode(long_range, lat_range, longitude, latitude, static_cast<std::uint8_t>(steps), hash);
    Neighbors neighbors = neighbors_of(hash);
    decode(long_range, lat_range, hash, area);

    // Near the edge of a box the estimated step may be too fine: then use one step less.
    bool decrease_step = false;
    {
        Area north, south, east, west;
        decode(long_range, lat_range, neighbors.north, north);
        decode(long_range, lat_range, neighbors.south, south);
        decode(long_range, lat_range, neighbors.east, east);
        decode(long_range, lat_range, neighbors.west, west);
        if (north.latitude.max < max_lat) decrease_step = true;
        if (south.latitude.min > min_lat) decrease_step = true;
        if (east.longitude.max < max_lon) decrease_step = true;
        if (west.longitude.min > min_lon) decrease_step = true;
    }
    if (steps > 1 && decrease_step) {
        steps--;
        encode(long_range, lat_range, longitude, latitude, static_cast<std::uint8_t>(steps), hash);
        neighbors = neighbors_of(hash);
        decode(long_range, lat_range, hash, area);
    }

    // Drop the neighbours the search area cannot reach.
    if (steps >= 2) {
        if (area.latitude.min < min_lat) neighbors.south = neighbors.south_west = neighbors.south_east = HashBits{};
        if (area.latitude.max > max_lat) neighbors.north = neighbors.north_east = neighbors.north_west = HashBits{};
        if (area.longitude.min < min_lon) neighbors.west = neighbors.south_west = neighbors.north_west = HashBits{};
        if (area.longitude.max > max_lon) neighbors.east = neighbors.south_east = neighbors.north_east = HashBits{};
    }
    return SearchArea{hash, neighbors, area};
}

inline std::uint64_t align_52_bits(const HashBits& hash) {
    return hash.bits << (52 - hash.step * 2);
}

inline double lat_distance(double lat1d, double lat2d) {
    return earth_radius_in_meters * std::fabs(deg_rad(lat2d) - deg_rad(lat1d));
}

// The haversine great-circle distance in meters.
inline double distance(double lon1d, double lat1d, double lon2d, double lat2d) {
    const double lon1r = deg_rad(lon1d);
    const double lon2r = deg_rad(lon2d);
    const double v = std::sin((lon2r - lon1r) / 2);
    if (v == 0.0) return lat_distance(lat1d, lat2d);// same longitude: cheaper
    const double lat1r = deg_rad(lat1d);
    const double lat2r = deg_rad(lat2d);
    const double u = std::sin((lat2r - lat1r) / 2);
    const double a = u * u + std::cos(lat1r) * std::cos(lat2r) * v * v;
    return 2.0 * earth_radius_in_meters * std::asin(std::sqrt(a));
}

// Is (x2, y2) in the width_m x height_m rectangle centered on (x1, y1)?
inline bool in_rectangle(double width_m, double height_m, double x1, double y1, double x2, double y2, double& dist) {
    if (lat_distance(y2, y1) > height_m / 2) return false;
    if (distance(x2, y2, x1, y2) > width_m / 2) return false;
    dist = distance(x1, y1, x2, y2);
    return true;
}

}  // namespace storage::geo
