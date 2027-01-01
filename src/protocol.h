#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <cfloat>

namespace wireview {
// Append new sources to preserve existing Afterburner sensor indices.
constexpr std::size_t connection_source = 26;
constexpr std::size_t cable_rating_source = 27;
constexpr std::size_t max_pin_current_source = 28;
constexpr std::size_t fault_status_source = 29;
constexpr std::size_t source_count = 30;
using Values = std::array<float, source_count>;
inline std::uint16_t u16(const std::uint8_t* b) {
    return std::uint16_t(b[0]) | (std::uint16_t(b[1]) << 8);
}
inline std::uint32_t u32(const std::uint8_t* b) {
    return std::uint32_t(u16(b)) | (std::uint32_t(u16(b + 2)) << 16);
}
inline int i16(const std::uint8_t* b) {
    const auto v = u16(b);
    return v < 32768 ? v : int(v) - 65536;
}
inline Values unavailable() {
    Values values;
    values.fill(FLT_MAX); // Afterburner SDK samples use FLT_MAX for unavailable data.
    values[connection_source] = 0;
    return values;
}
// Sensor response layouts, little endian with Pack=4. The part from the first pin
// record onwards is the same in all of them; only what precedes it differs.
struct FrameLayout {
    std::size_t size;
    std::size_t temperatures;    // int16 each, starting at offset 0
    std::size_t vdd;             // uint16 mV
    std::size_t fan_duty;        // uint8 %, 0 = the frame has no such field
    std::size_t pins;            // six 12-byte records
    bool zero_padding;           // padding is known to be zero on real devices
};
// WireView Pro II and its Noctua Edition.
inline constexpr FrameLayout pro2_layout{100, 4, 8, 10, 12, true};
// WireView II: a fan tachometer follows the duty. Temperatures 3 and 4 are reserved.
inline constexpr FrameLayout wireview2_layout{104, 2, 8, 10, 16, false};
// Compact WireView II layout: two temperatures and no fan fields.
inline constexpr FrameLayout wireview2_compact_layout{96, 2, 4, 0, 8, false};
constexpr std::size_t max_frame_size = 104;

constexpr std::uint8_t vendor_thermal_grizzly = 0xEF;
enum class Product : std::uint8_t {
    unknown = 0, pro2 = 5, pro2_noctua = 6, wireview2 = 7, wireview2_phanteks = 8
};
inline Product identify(const std::uint8_t* identity) {
    if (identity[0] != vendor_thermal_grizzly || identity[1] < 5 || identity[1] > 8)
        return Product::unknown;
    return static_cast<Product>(identity[1]);
}
inline bool is_wireview2(Product product) {
    return product == Product::wireview2 || product == Product::wireview2_phanteks;
}
// WireView II firmware has used both layouts, so choose by the measured reply size.
inline const FrameLayout* wireview2_layout_for(std::size_t reply_size) {
    if (reply_size == wireview2_layout.size) return &wireview2_layout;
    if (reply_size == wireview2_compact_layout.size) return &wireview2_compact_layout;
    return nullptr;
}

// Decode offsets explicitly so compiler packing cannot change the wire format.
inline bool decode(const std::uint8_t* b, std::size_t size, Values& output,
                   const FrameLayout& layout = pro2_layout, bool has_fan = true) {
    if (!b || size != layout.size || u16(b + layout.vdd) > 6000) return false;
    const auto tail = b + layout.pins + 72;
    const bool fan = has_fan && layout.fan_duty != 0;
    if (fan && b[layout.fan_duty] > 100) return false;
    if (layout.zero_padding && (b[layout.fan_duty + 1] || tail[11])) return false;
    auto v = unavailable();
    double total_power = 0;
    float max_current = 0;
    for (int pin = 0; pin < 6; ++pin) {
        const auto p = b + layout.pins + pin * 12;
        const int mv = i16(p);
        const auto ma = u32(p + 4);
        if (mv < -1000 || mv > 20000 || ma > 60000) return false;
        if (layout.zero_padding && u16(p + 2)) return false;
        const float volts = mv / 1000.0f;
        const float amps = ma / 1000.0f;
        v[3 + pin * 3] = volts;
        v[4 + pin * 3] = amps;
        v[5 + pin * 3] = volts * amps;
        if (amps > max_current) max_current = amps;
        total_power += double(mv) * ma / 1000000.0;
    }
    v[0] = float(total_power);
    v[max_pin_current_source] = max_current;
    // Like wireview-hwmon, retain the firmware's aggregate current reading.
    v[1] = u32(tail + 4) / 1000.0f;
    if (v[1] > 360) return false;
    v[2] = u16(tail + 8) / 1000.0f;
    if (v[2] > 20) return false;
    for (std::size_t t = 0; t < layout.temperatures; ++t) {
        const int raw = i16(b + t * 2);
        if (raw >= -400 && raw <= 2000) v[21 + t] = raw / 10.0f;
    }
    if (fan) v[25] = b[layout.fan_duty];
    v[connection_source] = 1;
    // hpwr_cap is an enum, not a watt value. Unknown values leave only this
    // source unavailable; the remaining measurements remain valid.
    constexpr float cable_ratings[] = {600, 450, 300, 150};
    if (tail[10] < 4) v[cable_rating_source] = cable_ratings[tail[10]];
    // Active faults as reported; FaultFilter confirms them before publication.
    v[fault_status_source] = u16(tail + 12);
    output = v;
    return true;
}
}
