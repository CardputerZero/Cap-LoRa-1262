#include "lora/lora_duty_cycle.hpp"
#include "lora/lora_radio_settings.hpp"
#include "test_support.hpp"

int main()
{
    using namespace cap_lora;
    using namespace std::chrono_literals;

    CHECK(!radio_settings_for_code("UNSET").complete());
    CHECK(!radio_settings_for_code("EU_866").complete());
    CHECK(!radio_settings_for_code("NZ_865").complete());
    CHECK(!radio_settings_for_code("LORA_24").complete());
    CHECK(step_radio_region({}, true).entry()->code == "US");
    CHECK(step_radio_region({}, false).entry()->code == "NP_865");
    CHECK(step_radio_region(radio_settings_for_code("NP_865"), true).entry()->code == "US");
    CHECK(step_radio_region(radio_settings_for_code("EU_433"), true).entry()->code == "EU_868");
    CHECK(kRadioRegions.size() == 26);
    std::size_t supported = 0;
    for (const auto& region : kRadioRegions) {
        const auto settings = radio_settings_for_code(region.code);
        CHECK(settings.entry() == &region);
        CHECK(settings.complete() == region.fits_cap());
        if (settings.complete()) ++supported;
        CHECK(region.tx_power_dbm() <= region.table_power_dbm);
        CHECK(region.tx_power_dbm() <= kCapMaxTxDbm);
    }
    CHECK(supported == 14);
    CHECK(radio_settings_for_code("EU_866").entry()->duty_permille == 25);
    CHECK(radio_settings_for_code("EU_866").entry()->router_duty_permille == 100);
    CHECK(radio_settings_for_code("NP_865").entry()->upper_khz == 868000);
    CHECK(!radio_settings_for_code("NP_865").preset());
    CHECK(!radio_settings_for_code("CN").preset());
    CHECK(radio_settings_for_code("EU_868").preset()->frequency_khz() == 869525);
    CHECK(radio_settings_for_code("EU_N_868").preset()->bandwidth_hz == 62500);

    // JP follows the Cap LoRa-1262 certification (922.0-923.4 MHz, 1.5-5.0 mW)
    // and ARIB STD-T108 rules for unit channels below 922.3 MHz.
    const auto& jp = *radio_settings_for_code("JP").preset();
    CHECK(jp.frequency_khz() == 922200);
    CHECK(jp.frequency_khz() * 1000 - jp.bandwidth_hz / 2 >= 922000 * 1000);
    CHECK(jp.frequency_khz() * 1000 + jp.bandwidth_hz / 2 <= 923400 * 1000);
    CHECK(jp.frequency_khz() * 1000 + jp.bandwidth_hz / 2 <= 922300 * 1000);  // Stays in the 5 ms LBT band.
    CHECK(jp.tx_power_dbm() >= 2 && jp.tx_power_dbm() <= 6);                 // 1.58-3.98 mW, inside 1.5-5.0 mW.
    CHECK(jp.duty_permille == 100);
    CHECK(jp.regulation.carrier_sense_us >= 5000);
    CHECK(jp.regulation.carrier_sense_dbm == -80);
    CHECK(jp.regulation.max_tx_ms == 4000);
    CHECK(jp.regulation.min_pause_ms == 50);
    CHECK(jp.spreading_factor() == 11);
    const auto jp_max_airtime = lora_airtime_us(127, jp.spreading_factor(), jp.bandwidth_hz, 5, 20);
    CHECK(jp_max_airtime > 2800000 && jp_max_airtime < 3000000);
    CHECK(airtime_allowed(jp, jp_max_airtime));
    CHECK(!airtime_allowed(jp, lora_airtime_us(127, 12, jp.bandwidth_hz, 5, 20)));  // SF12 would exceed 4 s.
    CHECK(!airtime_allowed(jp, 4000001));
    CHECK(airtime_allowed(jp, 4000000));
    CHECK(pause_remaining_us(jp, 0) == 50000);
    CHECK(pause_remaining_us(jp, 49999) == 1);
    CHECK(pause_remaining_us(jp, 50000) == 0);
    CHECK(carrier_sense_clear(jp, -80.5f));
    CHECK(!carrier_sense_clear(jp, -80.0f));
    CHECK(!carrier_sense_clear(jp, -40.0f));

    // Regions without extra rules keep SF12, no LBT, no frame or pause limit.
    const auto& us = *radio_settings_for_code("US").preset();
    CHECK(us.spreading_factor() == 12);
    CHECK(carrier_sense_clear(us, 0.0f));
    CHECK(airtime_allowed(us, lora_airtime_us(127, 12, us.bandwidth_hz, 5, 20)));
    CHECK(pause_remaining_us(us, 0) == 0);
    // Matches the previous SF12 airtime formula (LDRO on at both widths).
    CHECK(lora_airtime_us(127, 12, 125000, 5, 20) == (4 * (20 + 8 + 26 * 5) + 17) * 1000000LL * 4096 / (4 * 125000));
    CHECK(radio_settings_for_code("TH").preset()->duty_permille == 100);

    LoraDutyCycle duty;
    const auto now = LoraDutyCycle::Clock::time_point{100min + 59s};
    CHECK(!duty.reserve(now, 0us, 100));
    CHECK(!duty.reserve(now, 1min, 100));
    for (int i = 0; i < 180; ++i) CHECK(duty.reserve(now, 2s, 100));
    CHECK(!duty.reserve(now, 1us, 100));
    CHECK(!duty.reserve(now + 61min, 1us, 100));
    CHECK(duty.reserve(now + 61min, 1s, 1000));
    CHECK(duty.reserve(now + 62min, 1s, 100));
    return 0;
}
