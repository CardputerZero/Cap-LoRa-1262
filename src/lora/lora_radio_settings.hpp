#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace cap_lora {

inline constexpr int kCapMinKhz       = 868000;
inline constexpr int kCapMaxKhz       = 923000;
inline constexpr int kCapMaxTxDbm     = 22;
inline constexpr int kChatBandwidthHz = 125000;
inline constexpr int kChatSpreadingFactor = 12;

// Per-region transmit rules beyond the Meshtastic table. Zero disables a rule.
struct TxRegulation {
    int center_khz        = 0;  // 0 centers the carrier in the usable overlap.
    int spreading_factor  = kChatSpreadingFactor;
    int carrier_sense_us  = 0;  // Listen-before-talk window before every frame.
    int carrier_sense_dbm = 0;  // Busy at or above this instantaneous RSSI.
    int max_tx_ms         = 0;  // Longest single transmission.
    int min_pause_ms      = 0;  // Quiet time after a transmission ends.
};

// Japan (ARIB STD-T108, 20 mW-class specified low power station) narrowed to
// the Cap LoRa-1262 technical conformity certification: 922.0-923.4 MHz and
// 1.5-5.0 mW. 922.2 MHz is unit channel 32 (922.1-922.3 MHz), which keeps the
// 125 kHz signal inside one 200 kHz unit channel and inside the certified
// range. Channels below 922.3 MHz require 5 ms carrier sense at -80 dBm, at
// most 4 s per transmission and a 50 ms pause; the 10% hourly duty below is
// the per-channel 360 s/h cap, applied as a conservative upper bound. SF11
// keeps the largest 127-byte chat frame near 2.9 s, under the 4 s limit that
// SF12 (about 5.3 s) would exceed.
inline constexpr TxRegulation kJapanRegulation{922200, 11, 5000, -80, 4000, 50};

struct RadioRegion {
    std::string_view code;
    int lower_khz;
    int upper_khz;
    int table_power_dbm;
    int duty_permille;
    int bandwidth_hz         = kChatBandwidthHz;
    int router_duty_permille = 0;
    TxRegulation regulation{};

    constexpr int usable_lower_khz() const
    {
        return lower_khz > kCapMinKhz ? lower_khz : kCapMinKhz;
    }
    constexpr int usable_upper_khz() const
    {
        return upper_khz < kCapMaxKhz ? upper_khz : kCapMaxKhz;
    }
    constexpr int frequency_khz() const
    {
        return regulation.center_khz != 0 ? regulation.center_khz : (usable_lower_khz() + usable_upper_khz()) / 2;
    }
    constexpr float frequency_mhz() const
    {
        return frequency_khz() / 1000.0f;
    }
    constexpr float bandwidth_khz() const
    {
        return bandwidth_hz / 1000.0f;
    }
    constexpr int tx_power_dbm() const
    {
        return table_power_dbm < kCapMaxTxDbm ? table_power_dbm : kCapMaxTxDbm;
    }
    constexpr int spreading_factor() const
    {
        return regulation.spreading_factor;
    }
    constexpr bool fits_cap() const
    {
        const int carrier_hz = frequency_khz() * 1000;
        return carrier_hz - bandwidth_hz / 2 >= usable_lower_khz() * 1000 &&
               carrier_hz + bandwidth_hz / 2 <= usable_upper_khz() * 1000;
    }
};

// Meshtastic LoRa Region table through NP_865, in table order. Duty is
// stored in tenths of a percent to also represent EU_866's 2.5% limit.
// JP deliberately departs from Meshtastic (920.5-923.5 MHz, 13 dBm, no duty)
// to stay within the Cap's Japanese certification; see kJapanRegulation.
inline constexpr std::array kRadioRegions{
    RadioRegion{"US", 902000, 928000, 30, 1000},
    RadioRegion{"EU_433", 433000, 434000, 10, 100},
    RadioRegion{"EU_868", 869400, 869650, 27, 100},
    RadioRegion{"EU_866", 865600, 867600, 27, 25, 125000, 100},
    RadioRegion{"EU_N_868", 869400, 869650, 27, 100, 62500},
    RadioRegion{"CN", 470000, 510000, 19, 1000},
    RadioRegion{"JP", 922000, 923400, 5, 100, kChatBandwidthHz, 0, kJapanRegulation},
    RadioRegion{"ANZ", 915000, 928000, 30, 1000},
    RadioRegion{"ANZ_433", 433050, 434790, 14, 1000},
    RadioRegion{"KR", 920000, 923000, 23, 1000},
    RadioRegion{"TW", 920000, 925000, 27, 1000},
    RadioRegion{"RU", 868700, 869200, 20, 1000},
    RadioRegion{"IN", 865000, 867000, 30, 1000},
    RadioRegion{"NZ_865", 864000, 868000, 36, 1000},
    RadioRegion{"TH", 920000, 925000, 27, 100},
    RadioRegion{"UA_433", 433000, 434700, 10, 100},
    RadioRegion{"MY_433", 433000, 435000, 20, 1000},
    RadioRegion{"MY_919", 919000, 924000, 27, 1000},
    RadioRegion{"SG_923", 917000, 925000, 20, 1000},
    RadioRegion{"KZ_433", 433075, 434775, 10, 1000},
    RadioRegion{"KZ_863", 863000, 868000, 30, 1000},
    RadioRegion{"BR_902", 902000, 907500, 30, 1000},
    RadioRegion{"PH_433", 433000, 434700, 10, 1000},
    RadioRegion{"PH_868", 868000, 869400, 14, 1000},
    RadioRegion{"PH_915", 915000, 918000, 24, 1000},
    RadioRegion{"NP_865", 865000, 868000, 30, 1000},
};

struct RadioSettings {
    std::size_t region = 0;

    constexpr const RadioRegion* entry() const
    {
        return region > 0 && region <= kRadioRegions.size() ? &kRadioRegions[region - 1] : nullptr;
    }
    constexpr const RadioRegion* preset() const
    {
        const auto* choice = entry();
        return choice && choice->fits_cap() ? choice : nullptr;
    }
    constexpr bool complete() const
    {
        return preset() != nullptr;
    }
};

// LoRa time on air in microseconds, rounded up: explicit header, CRC on, and
// low-data-rate optimization when a symbol lasts 16 ms or more (RadioLib's
// automatic choice for the SX126x).
constexpr std::int64_t lora_airtime_us(std::size_t payload_size, int spreading_factor, int bandwidth_hz,
                                       int coding_rate, int preamble_symbols)
{
    const std::int64_t symbol_scale = 1000000LL * (1LL << spreading_factor);
    const bool ldro       = symbol_scale >= 16000LL * bandwidth_hz;
    const auto numerator  = 8 * static_cast<std::int64_t>(payload_size) - 4 * spreading_factor + 28 + 16;
    const auto divisor    = 4 * (spreading_factor - (ldro ? 2 : 0));
    const auto blocks     = numerator > 0 ? (numerator + divisor - 1) / divisor : 0;
    const auto quarters   = 4 * (preamble_symbols + 8 + blocks * coding_rate) + 17;
    return (quarters * symbol_scale + 4LL * bandwidth_hz - 1) / (4LL * bandwidth_hz);
}

constexpr bool airtime_allowed(const RadioRegion& region, std::int64_t airtime_us)
{
    return airtime_us > 0 &&
           (region.regulation.max_tx_ms == 0 || airtime_us <= region.regulation.max_tx_ms * 1000LL);
}

// Microseconds still to wait before the next frame may start.
constexpr std::int64_t pause_remaining_us(const RadioRegion& region, std::int64_t since_last_tx_end_us)
{
    const std::int64_t pause = region.regulation.min_pause_ms * 1000LL;
    return since_last_tx_end_us >= pause ? 0 : pause - since_last_tx_end_us;
}

constexpr bool carrier_sense_clear(const RadioRegion& region, float rssi_dbm)
{
    return region.regulation.carrier_sense_us == 0 || rssi_dbm < static_cast<float>(region.regulation.carrier_sense_dbm);
}

constexpr RadioSettings radio_settings_for_code(std::string_view code)
{
    for (std::size_t i = 0; i < kRadioRegions.size(); ++i) {
        if (kRadioRegions[i].code == code) return {i + 1};
    }
    return {};
}

constexpr RadioSettings step_radio_region(RadioSettings settings, bool forward)
{
    const auto size = kRadioRegions.size();
    if (!settings.entry()) return {forward ? 1 : size};
    const auto step = forward ? 1 : size - 1;
    return {(settings.region - 1 + step) % size + 1};
}

}  // namespace cap_lora
