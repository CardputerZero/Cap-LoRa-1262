#include "lora/cap_lora_1262.hpp"
#include "test_support.hpp"

#include <cstring>
#include <string_view>

int main()
{
    using namespace cp0_lora_board_profile;

    // The launcher-style compatible parser: NUL-separated list, first
    // non-empty entry, control characters sanitized and whitespace trimmed.
    const std::string_view q_compatible{"arduino,imola\0qcom,qrb2210\0qcom,qcm2290", 40};
    CHECK(first_compatible_entry(q_compatible) == "arduino,imola");
    CHECK(first_compatible_entry("raspberrypi,0-compute-module\n") == "raspberrypi,0-compute-module");
    CHECK(first_compatible_entry(std::string_view("\0\n\r  arduino,imola  \0qcom,qrb2210", 30)) == "arduino,imola");
    CHECK(first_compatible_entry("") == "");
    CHECK(compatible_board("arduino,imola") == Board::CARDPUTER_Q);
    CHECK(compatible_board("raspberrypi,0-compute-module") == Board::CARDPUTER_ZERO);
    CHECK(compatible_board("something,else") == Board::UNKNOWN);

    // The devicetree compatible string is authoritative; the /dev probe is
    // only a fallback when the property is missing or unrecognised.
    CHECK(resolve_board(nullptr, "arduino,imola", false, false) == Board::CARDPUTER_Q);
    CHECK(resolve_board(nullptr, "raspberrypi,0-compute-module", true, true) == Board::CARDPUTER_ZERO);
    CHECK(resolve_board(nullptr, "", true, true) == Board::CARDPUTER_Q);
    CHECK(resolve_board(nullptr, "something,else", true, true) == Board::CARDPUTER_Q);
    CHECK(resolve_board(nullptr, "something,else", true, false) == Board::CARDPUTER_ZERO);
    CHECK(resolve_board(nullptr, "something,else", false, true) == Board::CARDPUTER_ZERO);
    CHECK(resolve_board(nullptr, "something,else", false, false) == Board::CARDPUTER_ZERO);
    CHECK(resolve_board("", "arduino,imola", false, false) == Board::CARDPUTER_Q);
    CHECK(resolve_board("cardputerq", "raspberrypi,0-compute-module", true, true) == Board::CARDPUTER_Q);
    CHECK(resolve_board("cardputerzero", "arduino,imola", true, true) == Board::CARDPUTER_ZERO);
    CHECK(resolve_board("unknown", "arduino,imola", true, true) == Board::CARDPUTER_Q);
    CHECK(resolve_board("unknown", "raspberrypi,0-compute-module", true, true) == Board::CARDPUTER_ZERO);

    const Profile zero = profile_for(Board::CARDPUTER_ZERO);
    CHECK(std::strcmp(zero.gpio_chip, "/dev/gpiochip0") == 0);
    CHECK(zero.spi_device == nullptr);
    CHECK(zero.rst_offset == 26);
    CHECK(zero.busy_offset == 22);
    CHECK(zero.irq_offset == 23);
    CHECK(!zero.m5io_spi_bridge);
    CHECK(zero.uses_pi4io_i2c);
    CHECK(zero.max_tx_power_dbm == 22);

    const Profile q = profile_for(Board::CARDPUTER_Q);
    CHECK(std::strcmp(q.gpio_chip, "/dev/gpiochip2") == 0);
    CHECK(q.spi_device != nullptr && std::strcmp(q.spi_device, "/dev/spidev2.0") == 0);
    CHECK(q.rst_offset == 0);
    CHECK(q.busy_offset == 2);
    CHECK(q.irq_offset == 1);
    CHECK(q.m5io_spi_bridge);
    CHECK(!q.uses_pi4io_i2c);
    CHECK(q.max_tx_power_dbm == 14);

    // Radio profile shared with Unit C6L (EU_868): 869.525 MHz, BW125, SF12,
    // CR4/5, sync 0x34, preamble 20. The Cap module self-reports SX1261, so
    // CardputerQ clamps the region table's 27 dBm (already capped to 22 by
    // kCapMaxTxDbm) down to the proven 14 dBm.
    const auto settings = cap_lora::radio_settings_for_code("EU_868");
    const auto* region   = settings.preset();
    CHECK(region != nullptr);
    CHECK(region->frequency_mhz() == 869.525f);
    CHECK(region->bandwidth_khz() == 125.0f);
    CHECK(region->spreading_factor() == 12);
    CHECK(region->tx_power_dbm() == 22);
    CHECK(cap_lora::CODING_RATE == 5);
    CHECK(cap_lora::SYNC_WORD == 0x34);
    CHECK(cap_lora::PREAMBLE_SYMBOLS == 20);
    CHECK(cap_lora::TCXO_VOLTAGE == 3.0f);
    CHECK(cap_lora::CURRENT_LIMIT_MA == 140.0f);
    CHECK((region->tx_power_dbm() < q.max_tx_power_dbm ? region->tx_power_dbm() : q.max_tx_power_dbm) == 14);
    CHECK((region->tx_power_dbm() < zero.max_tx_power_dbm ? region->tx_power_dbm() : zero.max_tx_power_dbm) == 22);
    return 0;
}
