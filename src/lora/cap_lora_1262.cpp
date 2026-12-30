// Single translation unit for the Cap LoRa-1262 device and its platform helpers.

#include "cap_lora_1262.hpp"

#include <array>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <unistd.h>

#include <spdlog/spdlog.h>

#include "pw_digital_io/polarity.h"
#include "pw_digital_io_linux/digital_io.h"

namespace {
// M5IO-HUB SPI bridge: settle time after each CS transaction. The bridge MCU
// completes the transaction before returning MISO, but the SX1262 keeps
// executing commands for a short time and the BUSY line is only reachable
// through a slow command-style GPIO, so a fixed settle (as in the 12-04
// verified Python reference drive) replaces BUSY polling.
constexpr useconds_t kSpiBridgeSettleUs = 3000;
// The Cap needs a wider reset low pulse than RadioLib's default 1 ms; hold
// RST low for this long in addition to reset()'s own delay(1).
constexpr useconds_t kResetLowHoldUs = 10000;
// HAT_EN powers the Cap's 3V3 rail and level shifters; SPI reads all zeros
// until the rail has settled.
constexpr useconds_t kHatPowerSettleUs = 300000;

std::string printable_payload(const uint8_t* data, size_t length)
{
    std::string text;
    text.reserve(length);
    for (size_t i = 0; i < length; ++i) {
        const uint8_t byte = data[i];
        text.push_back(byte >= 0x20 && byte <= 0x7e ? static_cast<char>(byte) : '.');
    }
    return text;
}
}  // namespace

class MyRadioHal final : public RadioLibHal {
private:
    using Profile = cp0_lora_board_profile::Profile;
    std::shared_ptr<pw::spi::LinuxInitiator> spi_initiator_;
    std::shared_ptr<pw::digital_io::LinuxDigitalIoChip> gpio_chip_;
    const std::atomic<bool>* stop_requested_ = nullptr;
    std::atomic<RadioLibTime_t> cancellation_clock_ms_{0};
    Profile profile_{};
    int reset_fd_ = -1;
    int busy_fd_ = -1;
    int irq_fd_ = -1;

    bool stopRequested() const noexcept
    {
        return stop_requested_ && stop_requested_->load(std::memory_order_acquire);
    }

public:
    MyRadioHal(const std::shared_ptr<pw::spi::LinuxInitiator>& spi_initiator,
               const std::shared_ptr<pw::digital_io::LinuxDigitalIoChip>& gpio_chip,
               const std::atomic<bool>& stop_requested,
               const Profile& profile)
        : RadioLibHal(
              /* input */ 0,
              /* output */ 1,
              /* low */ 0,
              /* high */ 1,
              /* rising */ 1,
              /* falling */ 2),
          spi_initiator_(spi_initiator),
          gpio_chip_(gpio_chip),
          stop_requested_(&stop_requested),
          profile_(profile)
    {
    }
    bool probe()
    {
        if (!spi_initiator_ || !gpio_chip_) {
            return false;
        }
        return true;
    }
    void pinMode(uint32_t pin, uint32_t mode) override
    {
        if (pin == RADIOLIB_NC) return;
        const int offset = static_cast<int>(pin);
        const bool is_rst  = offset == profile_.rst_offset;
        const bool is_busy = offset == profile_.busy_offset;
        const bool is_irq  = offset == profile_.irq_offset;
        if (mode == GpioModeOutput) {
            (void)cp0_lora_backend::gpio_init_output_any(is_rst ? "LORA_RST_CHIP" : nullptr,
                                                         is_rst ? "LORA_RST_OFFSET" : nullptr, offset, 1,
                                                         is_rst ? &reset_fd_ : nullptr, "RadioLib output");
            return;
        }
        int* line_fd = is_busy ? &busy_fd_ : is_irq ? &irq_fd_ : nullptr;
        const char* chip_env = is_busy ? "LORA_BUSY_CHIP" : is_irq ? "LORA_IRQ_CHIP" : nullptr;
        const char* offset_env = is_busy ? "LORA_BUSY_OFFSET" : is_irq ? "LORA_IRQ_OFFSET" : nullptr;
        (void)cp0_lora_backend::gpio_init_input_any(chip_env, offset_env, offset, line_fd, "RadioLib input");
    }
    void digitalWrite(uint32_t pin, uint32_t value) override
    {
        if (pin == RADIOLIB_NC) return;
        const bool is_rst = static_cast<int>(pin) == profile_.rst_offset;
        const int line_fd = is_rst ? reset_fd_ : -1;
        (void)cp0_lora_backend::gpio_set_value_any(static_cast<int>(pin), line_fd, value ? 1 : 0);
        if (profile_.m5io_spi_bridge && is_rst && value == 0) ::usleep(kResetLowHoldUs);
    }
    uint32_t digitalRead(uint32_t pin) override
    {
        if (stopRequested()) return 0;
        if (pin == RADIOLIB_NC) return 0;
        const int offset = static_cast<int>(pin);
        // On CardputerQ the BUSY and IRQ lines live behind the M5IO-HUB
        // command-style GPIO: every read is a round trip of several
        // milliseconds, and the verified reference link never polled BUSY.
        // Report "not busy" here and rely on the SPI settle delay plus IRQ
        // status register polling instead.
        if (profile_.m5io_spi_bridge && offset == profile_.busy_offset) return 0;
        const int line_fd = offset == profile_.busy_offset ? busy_fd_
                            : offset == profile_.irq_offset ? irq_fd_
                                                            : -1;
        return cp0_lora_backend::gpio_get_value_any(static_cast<int>(pin), line_fd) > 0 ? 1U : 0U;
    }

    void attachInterrupt(uint32_t, void (*)(void), uint32_t) override
    {
    }
    void detachInterrupt(uint32_t) override
    {
    }

    void delay(RadioLibTime_t milliseconds) override
    {
        if (stopRequested()) return;
        ::usleep(static_cast<useconds_t>(milliseconds) * 1000U);
    }
    void delayMicroseconds(RadioLibTime_t microseconds) override
    {
        if (stopRequested()) return;
        ::usleep(static_cast<useconds_t>(microseconds));
    }
    RadioLibTime_t millis() override
    {
        struct timespec time;
        ::clock_gettime(CLOCK_MONOTONIC, &time);
        const auto now = static_cast<RadioLibTime_t>(time.tv_sec * 1000ULL + time.tv_nsec / 1000000ULL);
        if (!stopRequested()) return now;
        constexpr RadioLibTime_t kCancellationAdvanceMs = 1000;
        return now + cancellation_clock_ms_.fetch_add(kCancellationAdvanceMs, std::memory_order_relaxed) +
               kCancellationAdvanceMs;
    }
    RadioLibTime_t micros() override
    {
        struct timespec time;
        ::clock_gettime(CLOCK_MONOTONIC, &time);
        return static_cast<RadioLibTime_t>(time.tv_sec * 1000000ULL + time.tv_nsec / 1000ULL);
    }
    long pulseIn(uint32_t, uint32_t, RadioLibTime_t) override
    {
        return 0;
    }

    void spiBegin() override
    {
    }
    void spiBeginTransaction() override
    {
    }
    void spiTransfer(uint8_t* tx, size_t len, uint8_t* rx) override
    {
        if (stopRequested() || !spi_initiator_) {
            if (rx) std::memset(rx, 0, len);
            return;
        }
        uint8_t zeros[512] = {};
        if (len > sizeof(zeros)) {
            if (rx) std::memset(rx, 0, len);
            return;
        }
        const uint8_t* output = tx ? tx : zeros;
        uint8_t* input        = rx ? rx : zeros;
        const pw::ConstByteSpan output_bytes(reinterpret_cast<const std::byte*>(output), len);
        const pw::ByteSpan input_bytes(reinterpret_cast<std::byte*>(input), len);
        if (!spi_initiator_->WriteRead(output_bytes, input_bytes).ok() && rx) std::memset(rx, 0, len);
        if (profile_.m5io_spi_bridge) {
            if (spdlog::should_log(spdlog::level::debug)) {
                std::string tx_hex;
                for (size_t i = 0; i < len && i < 8; ++i) {
                    char byte[4] = {};
                    std::snprintf(byte, sizeof(byte), "%02X ", static_cast<unsigned>(output[i]));
                    tx_hex += byte;
                }
                spdlog::debug("[cap_lora] spi len={} tx={} rx0={:02X} rx1={:02X} rx2={:02X} rx3={:02X}", len, tx_hex,
                              static_cast<unsigned>(rx ? rx[0] : 0), static_cast<unsigned>(rx && len > 1 ? rx[1] : 0),
                              static_cast<unsigned>(rx && len > 2 ? rx[2] : 0),
                              static_cast<unsigned>(rx && len > 3 ? rx[3] : 0));
            }
            // The M5IO-HUB bridge mangles the SX1262 status byte that RadioLib
            // reads at byte 1 of every transfer (statusPos=1): it answers
            // 0xAA for plain writes/reads and sets the command-status bits on
            // the real status (e.g. 0x22 becomes 0x2A), both of which decode
            // to CMD_FAILED/CHIP_NOT_FOUND in RadioLib's SPIparseStatus and
            // would reject every command. The bridge does not delay data:
            // response data starts at the byte RadioLib expects (cmdLen + 1,
            // verified on device: register 0x0320 returns "SX1261 V2D 2D02"
            // at bytes 4..19), so only the status byte is normalised and no
            // byte shift is applied. Commands with parameters are checked
            // through the returned data and IRQ status instead.
            if (rx && len >= 2) {
                const uint8_t status = rx[1];
                const bool unreadable = status == 0x00 || status == 0xFF || (status & 0x0E) == 0x06 ||
                                        (status & 0x0E) == 0x08 || (status & 0x0E) == 0x0A;
                if (unreadable) {
                    spdlog::debug("[cap_lora] bridge status 0x{:02X} normalised to 0x22", static_cast<unsigned>(status));
                    rx[1] = 0x22;
                }
            }
            ::usleep(kSpiBridgeSettleUs);
        }
    }
    void spiEndTransaction() override
    {
    }
    void spiEnd() override
    {
    }
};

namespace {
// Reads the SX126x version string with the same transaction layout RadioLib
// uses (cmdLen=3, data at byte 4) so the device probe and RadioLib's own
// findChip() agree. Useful in logs to tell which Cap silicon answered.
std::string sx126x_version_string(pw::spi::LinuxInitiator& spi)
{
    std::array<uint8_t, 20> tx{};
    tx[0] = 0x1D;  // ReadRegister
    tx[1] = 0x03;
    tx[2] = 0x20;  // RADIOLIB_SX126X_REG_VERSION_STRING
    std::array<uint8_t, 20> rx{};
    const pw::ConstByteSpan output(reinterpret_cast<const std::byte*>(tx.data()), tx.size());
    const pw::ByteSpan input(reinterpret_cast<std::byte*>(rx.data()), rx.size());
    if (!spi.WriteRead(output, input).ok()) return {};
    std::string text(reinterpret_cast<const char*>(rx.data() + 4), 16);
    const auto nul = text.find('\0');
    if (nul != std::string::npos) text.resize(nul);
    for (char& character : text) {
        if (static_cast<unsigned char>(character) < 0x20 || static_cast<unsigned char>(character) > 0x7e)
            character = '.';
    }
    return text;
}
}  // namespace

namespace cp0_lora_board_profile {
Profile detect_board_profile()
{
    // Read the kernel devicetree compatible list exactly like the launcher:
    // first entry "arduino,imola" is CardputerQ,
    // "raspberrypi,0-compute-module" is CardputerZero.
    std::string first_compatible;
    const char* compatible_override = std::getenv(kCompatibleEnv);
    if (compatible_override != nullptr && compatible_override[0] != '\0') {
        first_compatible = first_compatible_entry(compatible_override);
    } else {
        std::ifstream file(kCompatiblePath, std::ios::binary);
        if (file) {
            std::ostringstream contents;
            contents << file.rdbuf();
            if (!file.bad() && !contents.bad()) first_compatible = first_compatible_entry(contents.str());
        }
    }
    const bool spidev2_present   = ::access("/dev/spidev2.0", F_OK) == 0;
    const bool gpiochip2_present = ::access("/dev/gpiochip2", F_OK) == 0;
    const Board board =
        resolve_board(std::getenv("CAP_LORA_BOARD"), first_compatible, spidev2_present, gpiochip2_present);
    spdlog::info("[cap_lora] board profile: {} (compatible='{}')",
                 board == Board::CARDPUTER_Q ? "cardputerq" : "cardputerzero", first_compatible);
    return profile_for(board);
}
}  // namespace cp0_lora_board_profile

bool cap_lora::CapLoRa1262::InitHard()
{
    profile_ = cp0_lora_board_profile::detect_board_profile();
    cp0_lora_backend::set_default_gpio_chip(profile_.gpio_chip);
    if (!cp0_lora_ext_power_controller::enable()) return false;
    if (!cp0_lora_hat_power_controller::enable(5)) {
        shutdown();
        return false;
    }
    if (profile_.uses_pi4io_i2c) {
        if (!cp0_lora_pi4io_controller::scan_and_initialize()) {
            shutdown();
            return false;
        }
    } else {
        // CardputerQ: HAT_EN is the ext_5v_out LED and the Cap's PI4IO expander
        // is neither wired to the accessible bus nor needed for SPI/GPIO.
        cp0_lora_pi4io_controller::set_status("not used");
    }
    if (profile_.board == cp0_lora_board_profile::Board::CARDPUTER_Q) ::usleep(kHatPowerSettleUs);
    char candidates[8][64] = {};
    const char* preferred = std::getenv("LORA_SPI_DEV");
    if ((preferred == nullptr || preferred[0] == '\0') && profile_.spi_device != nullptr) {
        preferred = profile_.spi_device;
    }
    const size_t candidate_count = cp0_lora_device_discovery::collect_spi_candidates(candidates, 8, preferred);
    int spi_fd = -1;
    for (size_t i = 0; i < candidate_count; ++i) {
        spi_fd = ::open(candidates[i], O_RDWR | O_CLOEXEC);
        if (spi_fd >= 0) {
            spi_device_ = candidates[i];
            break;
        }
    }
    if (spi_fd < 0) {
        shutdown();
        return false;
    }
    spi_initiator_ = std::make_shared<pw::spi::LinuxInitiator>(spi_fd, cap_lora::SPI_SPEED_HZ);
    const pw::spi::Config config{pw::spi::ClockPolarity::kActiveHigh, pw::spi::ClockPhase::kRisingEdge,
                                 pw::spi::BitsPerWord(8), pw::spi::BitOrder::kMsbFirst};
    if (!spi_initiator_->Configure(config).ok()) {
        shutdown();
        return false;
    }

    auto gpio = pw::digital_io::LinuxDigitalIoChip::Open(profile_.gpio_chip);
    if (!gpio.ok()) {
        shutdown();
        return false;
    }
    gpio_chip_ = std::make_shared<pw::digital_io::LinuxDigitalIoChip>(std::move(*gpio));

    hardware_ready_ = true;
    return true;
}
bool cap_lora::CapLoRa1262::InitModule()
{
    RadioHal_ = std::make_shared<MyRadioHal>(spi_initiator_, gpio_chip_, stop_requested_, profile_);
    MyModule_ = std::make_shared<Module>(RadioHal_.get(), RADIOLIB_NC, static_cast<uint32_t>(profile_.irq_offset),
                                         static_cast<uint32_t>(profile_.rst_offset),
                                         static_cast<uint32_t>(profile_.busy_offset));
    MyModule_->spiConfig.timeout = 100;
    sx1262_   = std::make_shared<SX1262>(MyModule_.get());
    return true;
}

bool cap_lora::CapLoRa1262::probe()
{
    if (!spi_initiator_ && !InitHard()) return false;
    if (!MyModule_ && !InitModule()) return false;
    if (RadioHal_->probe()) return true;
    shutdown();
    return false;
}
cap_lora::CapLoRa1262::CapLoRa1262() = default;
cap_lora::CapLoRa1262::~CapLoRa1262() { shutdown(); }

bool cap_lora::CapLoRa1262::service_radio()
{
    if (!sx1262_) return false;
    const uint32_t irq_flags = sx1262_->getIrqFlags();
    if (irq_flags != 0) spdlog::debug("[cap_lora] IRQ flags=0x{:04X}", irq_flags);
    const bool tx_done = transmitted_flag_.exchange(false, std::memory_order_acq_rel) ||
                         ((irq_flags & RADIOLIB_SX126X_IRQ_TX_DONE) != 0);
    if (tx_in_progress_ && tx_done) {
        const int16_t result = sx1262_->finishTransmit();
        last_tx_end_ = LoraDutyCycle::Clock::now();
        has_tx_end_ = true;
        tx_in_progress_ = false;
        tx_mode_ = false;
        tx_pending_ = result == RADIOLIB_ERR_NONE;
        if (result != RADIOLIB_ERR_NONE) {
            spdlog::error("[cap_lora] TX finishTransmit failed rc={}", result);
            return false;
        }
        ++tx_count_;
        spdlog::info("[cap_lora] TX done count={}", tx_count_);
        const int16_t rx_state = sx1262_->startReceive();
        if (rx_state != RADIOLIB_ERR_NONE) {
            spdlog::error("[cap_lora] RX re-arm after TX failed rc={}", rx_state);
            return false;
        }
        return true;
    }
    const bool rx_done = received_flag_.exchange(false, std::memory_order_acq_rel) ||
                         ((irq_flags & RADIOLIB_SX126X_IRQ_RX_DONE) != 0);
    if (!rx_done || tx_in_progress_) {
        // An RX timeout (or a lost arm) returns the SX1262 to standby. Without
        // this re-arm the poll loop would keep reading the same stale TIMEOUT
        // flag and the receiver would stay deaf until re-initialization.
        if (!tx_in_progress_ && (irq_flags & RADIOLIB_SX126X_IRQ_TIMEOUT) != 0) {
            spdlog::warn("[cap_lora] RX timeout; re-arming receive (irq=0x{:04X})", static_cast<unsigned>(irq_flags));
            // startReceive() runs the full RX stage (standby, IRQ mapping,
            // clearIrqStatus, packet params) before setRx.
            const int16_t rx_state = sx1262_->startReceive();
            if (rx_state != RADIOLIB_ERR_NONE) spdlog::error("[cap_lora] RX re-arm after timeout failed rc={}", rx_state);
        }
        return tx_pending_;
    }
    uint8_t buffer[128] = {};
    const size_t length = sx1262_->getPacketLength();
    const size_t read_length = length < sizeof(buffer) - 1 ? length : sizeof(buffer) - 1;
    const int16_t read_state = sx1262_->readData(buffer, read_length);
    if (read_state != RADIOLIB_ERR_NONE) {
        spdlog::warn("[cap_lora] RX readData failed rc={} len={} irq=0x{:04X}", read_state, length,
                     static_cast<unsigned>(irq_flags));
        (void)sx1262_->startReceive();
        return false;
    }
    queued_message_.assign(reinterpret_cast<const char*>(buffer), read_length);
    last_rssi_ = sx1262_->getRSSI();
    last_snr_ = sx1262_->getSNR();
    ++rx_count_;
    spdlog::info("[cap_lora] RX len={} rssi={:.1f} snr={:.1f} data='{}'", read_length, last_rssi_, last_snr_,
                 printable_payload(buffer, read_length));
    rx_pending_ = !queued_message_.empty();
    (void)sx1262_->startReceive();
    return true;
}

bool cap_lora::CapLoRa1262::initialize(RadioSettings settings)
{
    const auto* region = settings.preset();
    if (!region || tx_in_progress_ || stop_requested_.load(std::memory_order_acquire)) return false;
    if (initialized_) {
        shutdown();
        if (stop_requested_.load(std::memory_order_acquire)) return false;
    }
    if (!sx1262_ && !probe()) return false;
    if (stop_requested_.load(std::memory_order_acquire)) {
        shutdown();
        return false;
    }
    // The Cap self-reports SX1261 and its PA is rated to 15 dBm; 14 dBm is the
    // value proven against Unit C6L. CardputerZero keeps the region table
    // ceiling (kCapMaxTxDbm).
    const int8_t tx_power = static_cast<int8_t>(std::min(region->tx_power_dbm(), profile_.max_tx_power_dbm));
    // LDO matches the verified Python link and the Unit C6L firmware (the Cap
    // has no DC-DC inductor); RadioLib's DCDC default would be wrong here.
    const int16_t begin_state = sx1262_->begin(
        region->frequency_mhz(), region->bandwidth_khz(), static_cast<uint8_t>(region->spreading_factor()), CODING_RATE,
        SYNC_WORD, tx_power, PREAMBLE_SYMBOLS, TCXO_VOLTAGE, /*useRegulatorLDO=*/true);
    if (spi_initiator_) chip_version_ = sx126x_version_string(*spi_initiator_);
    if (begin_state != RADIOLIB_ERR_NONE) {
        spdlog::error("[cap_lora] SX1262 begin failed rc={} version='{}' region={} spi='{}'", begin_state, chip_version_,
                      std::string_view(region->code), spi_device_);
        shutdown();
        return false;
    }
    spdlog::info(
        "[cap_lora] SX1262 init ok version='{}' region={} freq={:.3f} bw={:.1f} sf={} cr=4/{} sync=0x{:02X} preamble={} "
        "power={}dBm ldo=1 spi='{}'",
        chip_version_, std::string_view(region->code), region->frequency_mhz(), region->bandwidth_khz(),
        static_cast<unsigned>(region->spreading_factor()), CODING_RATE, static_cast<unsigned>(SYNC_WORD),
        PREAMBLE_SYMBOLS, static_cast<int>(tx_power), spi_device_);
    if (sx1262_->setCurrentLimit(CURRENT_LIMIT_MA) != RADIOLIB_ERR_NONE ||
        sx1262_->setDio2AsRfSwitch(true) != RADIOLIB_ERR_NONE) {
        shutdown();
        return false;
    }
    sx1262_->setPacketReceivedAction(&CapLoRa1262::on_packet_received);
    sx1262_->setPacketSentAction(&CapLoRa1262::on_packet_transmitted);
    initialized_ = true;
    tx_in_progress_ = false;
    tx_mode_ = false;
    has_sent_message_ = false;
    rx_pending_ = false;
    tx_pending_ = false;
    queued_message_.clear();
    last_tx_.clear();
    rx_count_ = 0;
    tx_count_ = 0;
    has_tx_end_ = false;
    received_flag_.store(false, std::memory_order_release);
    transmitted_flag_.store(false, std::memory_order_release);
    if (!set_rx_mode()) {
        shutdown();
        return false;
    }
    radio_settings_ = settings;
    return true;
}

bool cap_lora::CapLoRa1262::set_rx_mode()
{
    if (!initialized_ || !sx1262_ || tx_in_progress_) return false;
    if (sx1262_->startReceive() != RADIOLIB_ERR_NONE) return false;
    tx_mode_ = false;
    return true;
}

bool cap_lora::CapLoRa1262::set_tx_mode()
{
    if (!initialized_ || !sx1262_ || tx_in_progress_) return false;
    if (sx1262_->standby() != RADIOLIB_ERR_NONE) return false;
    tx_mode_ = true;
    return true;
}

pw::Result<std::string> cap_lora::CapLoRa1262::msg_poll()
{
    if (!initialized_) return pw::Status::Unavailable();
    (void)service_radio();
    if (!rx_pending_ || queued_message_.empty()) return pw::Status::Unavailable();
    rx_pending_ = false;
    std::string message = queued_message_;
    queued_message_.clear();
    return message;
}

pw::Result<bool> cap_lora::CapLoRa1262::msg_send(const std::string& payload)
{
    if (payload.empty() || payload.size() > kMaxTextPayload) return pw::Status::InvalidArgument();
    if (!initialized_) return pw::Status::Unavailable();
    if (!sx1262_ || tx_in_progress_) return pw::Status::FailedPrecondition();
    const auto prepared = prepare_regulated_tx(payload.size());
    if (!prepared.ok()) return prepared;
    const int16_t standby_state = sx1262_->standby();
    if (standby_state != RADIOLIB_ERR_NONE) {
        spdlog::error("[cap_lora] TX standby failed rc={}", standby_state);
        return pw::Status::Internal();
    }
    received_flag_.store(false, std::memory_order_release);
    transmitted_flag_.store(false, std::memory_order_release);
    const int16_t start_state =
        sx1262_->startTransmit(reinterpret_cast<const uint8_t*>(payload.data()), payload.size());
    if (start_state != RADIOLIB_ERR_NONE) {
        spdlog::error("[cap_lora] TX startTransmit failed rc={}", start_state);
        (void)sx1262_->startReceive();
        return pw::Status::Internal();
    }
    tx_in_progress_ = true;
    tx_mode_ = true;
    has_sent_message_ = true;
    last_tx_ = payload;
    tx_pending_ = false;
    spdlog::info("[cap_lora] TX len={} data='{}'", payload.size(),
                 printable_payload(reinterpret_cast<const uint8_t*>(payload.data()), payload.size()));
    return true;
}

// Applies the region's transmit rules in the order the regulation sees them:
// frame length, pause after the previous frame, carrier sense, then hourly
// duty. Duty is charged last so a busy channel does not consume budget.
pw::Status cap_lora::CapLoRa1262::prepare_regulated_tx(std::size_t payload_size)
{
    const auto& region = *radio_settings_.preset();
    const LoraDutyCycle::Airtime airtime{sx1262_->getTimeOnAir(payload_size)};
    if (!airtime_allowed(region, airtime.count())) return pw::Status::OutOfRange();
    if (has_tx_end_) {
        const auto since = std::chrono::duration_cast<std::chrono::microseconds>(LoraDutyCycle::Clock::now() - last_tx_end_);
        const auto wait  = pause_remaining_us(region, since.count());
        // At most min_pause_ms (50 ms for JP), short enough to block the UI thread.
        if (wait > 0) std::this_thread::sleep_for(std::chrono::microseconds{wait});
    }
    if (region.regulation.carrier_sense_us > 0 && !channel_clear(region)) return pw::Status::Aborted();
    if (region.duty_permille < 1000 && !duty_cycle_.reserve(LoraDutyCycle::Clock::now(), airtime, region.duty_permille)) {
        return pw::Status::ResourceExhausted();
    }
    return pw::OkStatus();
}

// Listen before talk. The SX1262 has no energy-detect LBT, so sample the
// instantaneous RSSI in continuous RX for the whole window; any sample at or
// above the threshold marks the channel busy. The final sample is taken after
// the window has elapsed so the sensed span is never shorter than required.
// CAD is not used: it only detects LoRa preambles, not arbitrary carriers.
bool cap_lora::CapLoRa1262::channel_clear(const RadioRegion& region)
{
    if (tx_mode_ && sx1262_->startReceive() != RADIOLIB_ERR_NONE) return false;
    tx_mode_ = false;
    const auto window = std::chrono::microseconds{region.regulation.carrier_sense_us};
    const auto start  = LoraDutyCycle::Clock::now();
    for (;;) {
        const bool elapsed = LoraDutyCycle::Clock::now() - start >= window;
        if (!carrier_sense_clear(region, sx1262_->getRSSI(false))) return false;
        if (elapsed) return true;
    }
}

bool cap_lora::CapLoRa1262::send(const std::string& payload)
{
    const auto result = msg_send(payload);
    return result.ok() && *result;
}

void cap_lora::CapLoRa1262::request_stop() noexcept
{
    stop_requested_.store(true, std::memory_order_release);
    cp0_lora_pi4io_controller::request_stop();
}

void cap_lora::CapLoRa1262::clear_stop() noexcept
{
    stop_requested_.store(false, std::memory_order_release);
    cp0_lora_pi4io_controller::clear_stop();
}

void cap_lora::CapLoRa1262::shutdown()
{
    initialized_ = false;
    hardware_ready_ = false;
    chip_version_.clear();
    tx_in_progress_ = false;
    tx_mode_ = false;
    rx_pending_ = false;
    tx_pending_ = false;
    queued_message_.clear();
    if (sx1262_) {
        (void)sx1262_->standby();
        (void)sx1262_->sleep();
    }
    sx1262_.reset();
    MyModule_.reset();
    cp0_lora_pi4io_controller::shutdown();
    cp0_lora_hat_power_controller::shutdown();
    cp0_lora_ext_power_controller::restore();
    cp0_lora_backend::gpio_release_all();
    RadioHal_.reset();
    spi_initiator_.reset();
    gpio_chip_.reset();
}

bool cap_lora::CapLoRa1262::setup(RadioSettings settings) { return initialize(settings); }
bool cap_lora::CapLoRa1262::StartServer(RadioSettings settings) { return initialize(settings); }
void cap_lora::CapLoRa1262::StopServer() { shutdown(); }
bool cap_lora::CapLoRa1262::isReady() const { return initialized_; }
bool cap_lora::CapLoRa1262::exec_send(const char* payload) { return payload != nullptr && send(payload); }
void cap_lora::CapLoRa1262::exec_poll() { if (initialized_) (void)service_radio(); }
void cap_lora::CapLoRa1262::start_receive() { if (initialized_) (void)set_rx_mode(); }
void cap_lora::CapLoRa1262::set_tx_mode(bool enabled) { if (enabled) (void)set_tx_mode(); else (void)set_rx_mode(); }

void cap_lora::CapLoRa1262::get_info(LoraInfo* info, bool drain_events) const
{
    if (!info) return;
    *info = LoraInfo{};
    std::snprintf(info->spi_device, sizeof(info->spi_device), "%s", spi_device_.c_str());
    if (initialized_) {
        const char* version = chip_version_.empty() ? "SX1262" : chip_version_.c_str();
        std::snprintf(info->diag, sizeof(info->diag), "%s ready", version);
    } else {
        std::snprintf(info->diag, sizeof(info->diag), "SX1262 not initialized");
    }
    std::snprintf(info->pi4io_status, sizeof(info->pi4io_status), "%s", cp0_lora_pi4io_controller::status());
    info->initialized = initialized_ ? 1 : 0;
    info->hw_ready = initialized_ ? 1 : 0;
    if (initialized_) {
        const auto& region = *radio_settings_.preset();
        info->frequency_mhz    = region.frequency_mhz();
        info->bandwidth_khz    = region.bandwidth_khz();
        info->output_power_dbm =
            static_cast<int8_t>(std::min(region.tx_power_dbm(), profile_.max_tx_power_dbm));
        info->spreading_factor = static_cast<uint8_t>(region.spreading_factor());
    }
    info->tx_mode = tx_mode_ ? 1 : 0;
    info->tx_in_progress = tx_in_progress_ ? 1 : 0;
    info->has_sent_message = has_sent_message_ ? 1 : 0;
    info->rx_event = rx_pending_ ? 1 : 0;
    info->tx_event = tx_pending_ ? 1 : 0;
    if (!queued_message_.empty()) std::snprintf(info->last_rx, sizeof(info->last_rx), "%s", queued_message_.c_str());
    if (!last_tx_.empty()) std::snprintf(info->last_tx, sizeof(info->last_tx), "%s", last_tx_.c_str());
    info->rssi = last_rssi_;
    info->snr = last_snr_;
    info->rx_count = rx_count_;
    info->tx_count = tx_count_;
    if (drain_events) {
        rx_pending_ = false;
        tx_pending_ = false;
        queued_message_.clear();
    }
}

// Amalgamated from cp0_lora_device_discovery.cpp.

#include <cstdio>
#include <cstring>

namespace cp0_lora_device_discovery {

size_t collect_spi_candidates(char out[][64], size_t max_count, const char* preferred)
{
    if (out == nullptr || max_count == 0) return 0;

    size_t count          = 0;
    auto append_candidate = [&](const char* path) {
        if (path == nullptr || path[0] == '\0') return;
        for (size_t i = 0; i < count; ++i) {
            if (strcmp(out[i], path) == 0) return;
        }
        if (count < max_count) {
            snprintf(out[count], 64, "%s", path);
            ++count;
        }
    };

    if (preferred != nullptr && preferred[0] != '\0') {
        append_candidate(preferred);
        return count;
    }

    append_candidate("/dev/spidev0.1");
    append_candidate("/dev/spidev0.0");
    return count;
}

}  // namespace cp0_lora_device_discovery

// GPIO access is intentionally expressed only through pw_digital_io_linux.
// The integer handles below are compatibility tokens for the existing
// RadioLib adapter; they never expose Linux GPIO file descriptors.
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <string>

namespace cp0_lora_backend {
namespace {
using Chip   = pw::digital_io::LinuxDigitalIoChip;
using Input  = pw::digital_io::LinuxDigitalIn;
using Output = pw::digital_io::LinuxDigitalOut;

std::mutex gpio_mutex;
std::map<std::string, std::shared_ptr<Chip>> chips;
std::map<int, std::shared_ptr<Input>> inputs;
std::map<int, std::shared_ptr<Output>> outputs;
std::map<int, std::shared_ptr<Output>> output_tokens;
int next_token = 1;
// Overridable default so the same RadioLib adapter can address gpiochip0 on
// CardputerZero or gpiochip2 (M5IO-HUB HAT GPIO) on CardputerQ.
std::string default_gpio_chip = "/dev/gpiochip0";

std::shared_ptr<Chip> get_chip(const char* path)
{
    const std::string key = path && path[0] ? path : default_gpio_chip;
    const auto found      = chips.find(key);
    if (found != chips.end()) return found->second;
    auto opened = Chip::Open(key.c_str());
    if (!opened.ok()) return nullptr;
    auto chip = std::make_shared<Chip>(std::move(*opened));
    chips.emplace(key, chip);
    return chip;
}

bool resolve_line(const char* chip_env, const char* offset_env, int gpio, std::string* chip_path, uint32_t* offset)
{
    const auto resolution = cp0_lora_gpio_offset_policy::resolve(offset_env ? std::getenv(offset_env) : nullptr, gpio);
    if (!resolution.valid() || chip_path == nullptr || offset == nullptr) return false;
    *chip_path = chip_env && std::getenv(chip_env) && std::getenv(chip_env)[0] ? std::getenv(chip_env) : default_gpio_chip;
    *offset = static_cast<uint32_t>(resolution.offset);
    return true;
}

int ensure_output(int gpio, const char* chip_env, const char* offset_env, int value)
{
    std::string path;
    uint32_t offset = 0;
    if (!resolve_line(chip_env, offset_env, gpio, &path, &offset)) return -1;
    std::lock_guard<std::mutex> lock(gpio_mutex);
    auto found = outputs.find(gpio);
    if (found != outputs.end())
        return found->second->SetState(value ? pw::digital_io::State::kActive : pw::digital_io::State::kInactive).ok()
                   ? 0
                   : -1;
    auto chip = get_chip(path.c_str());
    if (!chip) return -1;
    auto line = chip->GetOutputLine({offset, pw::digital_io::Polarity::kActiveHigh,
                                     value ? pw::digital_io::State::kActive : pw::digital_io::State::kInactive});
    if (!line.ok()) return -1;
    auto output = std::make_shared<Output>(std::move(*line));
    if (!output->Enable().ok() ||
        !output->SetState(value ? pw::digital_io::State::kActive : pw::digital_io::State::kInactive).ok())
        return -1;
    outputs.emplace(gpio, std::move(output));
    return 0;
}

int ensure_input(int gpio, const char* chip_env, const char* offset_env)
{
    std::string path;
    uint32_t offset = 0;
    if (!resolve_line(chip_env, offset_env, gpio, &path, &offset)) return -1;
    std::lock_guard<std::mutex> lock(gpio_mutex);
    if (inputs.find(gpio) != inputs.end()) return 0;
    auto chip = get_chip(path.c_str());
    if (!chip) return -1;
    auto line = chip->GetInputLine({offset, pw::digital_io::Polarity::kActiveHigh});
    if (!line.ok()) return -1;
    auto input = std::make_shared<Input>(std::move(*line));
    if (!input->Enable().ok()) return -1;
    inputs.emplace(gpio, std::move(input));
    return 0;
}
}  // namespace

void set_default_gpio_chip(const char* path)
{
    std::lock_guard<std::mutex> lock(gpio_mutex);
    default_gpio_chip = path && path[0] ? path : "/dev/gpiochip0";
}

int gpio_init_output(int gpio, int value)
{
    return ensure_output(gpio, nullptr, nullptr, value);
}

int gpio_get_value(int gpio)
{
    std::lock_guard<std::mutex> lock(gpio_mutex);
    const auto found = inputs.find(gpio);
    if (found == inputs.end()) return -1;
    const auto state = found->second->GetState();
    return state.ok() && *state == pw::digital_io::State::kActive ? 1 : (state.ok() ? 0 : -1);
}

bool gpio_open_output_line(const char* chip_path, int offset, int value, int* line_fd)
{
    if (line_fd == nullptr) return false;
    std::lock_guard<std::mutex> lock(gpio_mutex);
    std::string path = chip_path && chip_path[0] ? chip_path : default_gpio_chip;
    auto chip = get_chip(path.c_str());
    if (!chip) return false;
    auto line = chip->GetOutputLine({static_cast<uint32_t>(offset), pw::digital_io::Polarity::kActiveHigh,
                                     value ? pw::digital_io::State::kActive : pw::digital_io::State::kInactive});
    if (!line.ok()) return false;
    auto output = std::make_shared<Output>(std::move(*line));
    if (!output->Enable().ok()) return false;
    const int token = next_token++;
    output_tokens.emplace(token, std::move(output));
    *line_fd = token;
    return true;
}

bool gpio_set_output_line_value(int line_fd, int value)
{
    std::lock_guard<std::mutex> lock(gpio_mutex);
    const auto found = output_tokens.find(line_fd);
    if (found == output_tokens.end()) return false;
    return found->second->SetState(value ? pw::digital_io::State::kActive : pw::digital_io::State::kInactive).ok();
}

int gpio_init_output_any(const char* chip_env_name, const char* offset_env_name, int gpio, int value, int* line_fd,
                         const char*)
{
    if (line_fd && *line_fd >= 0) return gpio_set_output_line_value(*line_fd, value) ? 0 : -1;
    return ensure_output(gpio, chip_env_name, offset_env_name, value);
}

int gpio_init_input_any(const char* chip_env_name, const char* offset_env_name, int gpio, int* line_fd, const char*)
{
    if (line_fd && *line_fd >= 0) return 0;
    const int result = ensure_input(gpio, chip_env_name, offset_env_name);
    if (line_fd) *line_fd = -1;
    return result;
}

int gpio_init_input_irq_any(const char* chip_env_name, const char* offset_env_name, int gpio, int* line_fd, const char*,
                            GpioIrqFdType* fd_type)
{
    if (fd_type) *fd_type = GpioIrqFdType::NONE;
    // Keep IRQ handling in the existing bounded radio poll loop. The line is
    // still opened by pw_digital_io_linux, so no raw Linux fd is required.
    return gpio_init_input_any(chip_env_name, offset_env_name, gpio, line_fd, "IRQ");
}

int gpio_get_value_any(int gpio, int)
{
    return gpio_get_value(gpio);
}

int gpio_set_value_any(int gpio, int, int value)
{
    std::lock_guard<std::mutex> lock(gpio_mutex);
    const auto found = outputs.find(gpio);
    if (found == outputs.end()) return -1;
    return found->second->SetState(value ? pw::digital_io::State::kActive : pw::digital_io::State::kInactive).ok() ? 0
                                                                                                                   : -1;
}

void gpio_release_all()
{
    std::lock_guard<std::mutex> lock(gpio_mutex);
    output_tokens.clear();
    outputs.clear();
    inputs.clear();
    chips.clear();
}

}  // namespace cp0_lora_backend

// Amalgamated from cp0_lora_hat_power_controller.cpp.

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <string>
#include <unistd.h>

#ifndef SLOGI
#define SLOGI(...)                  \
    do {                            \
        std::printf("[cap_lora] "); \
        std::printf(__VA_ARGS__);   \
        std::printf("\n");          \
    } while (0)
#endif

namespace cp0_lora_hat_power_controller {
namespace {

constexpr const char* LED_BRIGHTNESS_PATH = "/sys/class/leds/ext_5v_out/brightness";

enum class Backend {
    NONE,
    LED,
    GPIO,
};

std::mutex power_mutex;
Backend backend    = Backend::NONE;
int line_fd        = -1;
int line_offset    = 5;
char chip_path[64] = "";
std::string saved_brightness;

bool read_text_file(const char* path, std::string* value)
{
    if (path == nullptr || value == nullptr) return false;
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    char buffer[32] = {};
    ssize_t count;
    do {
        count = read(fd, buffer, sizeof(buffer) - 1);
    } while (count < 0 && errno == EINTR);
    const int saved_errno = errno;
    close(fd);
    errno = saved_errno;
    if (count <= 0) return false;
    while (count > 0 && (buffer[count - 1] == '\n' || buffer[count - 1] == '\r')) --count;
    value->assign(buffer, static_cast<size_t>(count));
    return !value->empty();
}

bool write_text_file(const char* path, const char* value)
{
    if (path == nullptr || value == nullptr) return false;
    const int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return false;
    const size_t length = strlen(value);
    ssize_t count;
    do {
        count = write(fd, value, length);
    } while (count < 0 && errno == EINTR);
    const int saved_errno = errno;
    close(fd);
    errno = saved_errno;
    return count == static_cast<ssize_t>(length);
}

void log_result(const char* stage, bool gpio_ok)
{
    const char* chip = chip_path[0] ? chip_path : "default";
    SLOGI("5VDBG %s gpio=%s chip=%s[%d]", stage ? stage : "?", gpio_ok ? "ok" : "fail", chip, line_offset);
}

enum class PrepareResult {
    READY,
    UNAVAILABLE,
    INVALID_OFFSET,
};

PrepareResult prepare_line(bool explicit_override)
{
    const char* chip_env   = getenv("HAT_5VOUT_CHIP");
    const char* offset_env = getenv("HAT_5VOUT_OFFSET");
    if (!explicit_override || !chip_env || !chip_env[0] || !offset_env || !offset_env[0] ||
        strlen(chip_env) >= sizeof(chip_path))
        return PrepareResult::INVALID_OFFSET;
    const auto offset_resolution = cp0_lora_gpio_offset_policy::resolve(offset_env, 5);
    if (!offset_resolution.valid()) return PrepareResult::INVALID_OFFSET;
    snprintf(chip_path, sizeof(chip_path), "%s", chip_env);
    line_offset = offset_resolution.offset;
    if (line_fd >= 0) return PrepareResult::READY;
    return cp0_lora_backend::gpio_open_output_line(chip_path, line_offset, 1, &line_fd) ? PrepareResult::READY
                                                                                        : PrepareResult::UNAVAILABLE;
}

}  // namespace

bool enable(int fallback_gpio)
{
    std::lock_guard<std::mutex> lock(power_mutex);
    (void)fallback_gpio;
    if (backend != Backend::NONE) return true;

    const bool explicit_override = getenv("HAT_5VOUT_CHIP") != nullptr || getenv("HAT_5VOUT_OFFSET") != nullptr;
    if (!explicit_override && read_text_file(LED_BRIGHTNESS_PATH, &saved_brightness)) {
        if (write_text_file(LED_BRIGHTNESS_PATH, "1")) {
            backend = Backend::LED;
            SLOGI("5VDBG enabled via %s (saved=%s)", LED_BRIGHTNESS_PATH, saved_brightness.c_str());
            usleep(50000);
            return true;
        }
        saved_brightness.clear();
        SLOGI("5VDBG write %s failed errno=%d", LED_BRIGHTNESS_PATH, errno);
        return false;
    }
    if (!explicit_override) {
        SLOGI("5VDBG %s unavailable; refusing implicit GPIO fallback", LED_BRIGHTNESS_PATH);
        return false;
    }

    const PrepareResult prepared = prepare_line(explicit_override);
    if (prepared == PrepareResult::INVALID_OFFSET) {
        SLOGI("5VDBG invalid/incomplete HAT_5VOUT_CHIP+HAT_5VOUT_OFFSET override");
        return false;
    }
    if (prepared == PrepareResult::READY && cp0_lora_backend::gpio_set_output_line_value(line_fd, 0)) {
        backend = Backend::GPIO;
        log_result("gpio_set", true);
        usleep(50000);
        return true;
    }
    if (line_fd >= 0) {
        line_fd = -1;
    }
    SLOGI("5VDBG no safe HAT power control path; refusing GPIO5 fallback");
    return false;
}

void shutdown()
{
    std::lock_guard<std::mutex> lock(power_mutex);
    if (backend == Backend::LED) {
        if (!saved_brightness.empty() && !write_text_file(LED_BRIGHTNESS_PATH, saved_brightness.c_str()))
            SLOGI("5VDBG restore %s failed errno=%d", LED_BRIGHTNESS_PATH, errno);
    }
    if (line_fd >= 0) {
        if (!cp0_lora_backend::gpio_set_output_line_value(line_fd, 1))
            SLOGI("5VDBG disable gpio line failed errno=%d", errno);
        line_fd = -1;
    }
    backend = Backend::NONE;
    saved_brightness.clear();
    chip_path[0] = '\0';
    line_offset  = 5;
}

}  // namespace cp0_lora_hat_power_controller

// Amalgamated from cp0_lora_ext_power_controller.cpp.

namespace cp0_lora_ext_power_controller {
namespace {

enum class Output : std::size_t {
    EXT5V = 0,
    GROVE5V,
    COUNT,
};

constexpr std::array<const char*, static_cast<std::size_t>(Output::COUNT)> kBrightnessPaths = {{
    "/sys/class/leds/ext_5v_out/brightness",
    "/sys/class/leds/grove_5v_out/brightness",
}};
constexpr unsigned int kPowerSettleUs = 150000;

struct OutputState {
    int previous_value = 0;
    bool restore_needed = false;
};

std::array<OutputState, static_cast<std::size_t>(Output::COUNT)> output_states{};
std::mutex output_mutex;
bool active = false;

bool read_value(const char* path, int* value)
{
    if (!path || !value) return false;
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    char buffer[16] = {};
    ssize_t size;
    do {
        size = read(fd, buffer, sizeof(buffer) - 1);
    } while (size < 0 && errno == EINTR);
    close(fd);
    if (size <= 0) return false;
    char* end = nullptr;
    errno = 0;
    const long parsed = std::strtol(buffer, &end, 10);
    if (errno != 0 || end == buffer) return false;
    *value = static_cast<int>(parsed);
    return true;
}

bool write_value(const char* path, int value)
{
    if (!path) return false;
    const int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return false;
    char buffer[16] = {};
    const int length = std::snprintf(buffer, sizeof(buffer), "%d", value);
    const ssize_t written = length > 0 ? write(fd, buffer, static_cast<std::size_t>(length)) : -1;
    close(fd);
    return written == length;
}

void restore_locked() noexcept
{
    for (std::size_t index = 0; index < output_states.size(); ++index) {
        auto& output = output_states[index];
        if (!output.restore_needed) continue;
        if (write_value(kBrightnessPaths[index], output.previous_value)) {
            output.restore_needed = false;
        } else {
            SLOGI("ExtPort restore failed: %s", kBrightnessPaths[index]);
        }
    }
    active = false;
}

}  // namespace

bool enable()
{
    std::lock_guard<std::mutex> lock(output_mutex);
    if (active) return true;

    // CardputerQ only exposes one of the two 5V outputs (ext_5v_out; the
    // grove rail is split into grove_5v_out_iic/_uart). A rail whose LED file
    // does not exist is skipped instead of failing the whole power-up; at
    // least one output must still be available and readable.
    bool any_available = false;
    for (std::size_t index = 0; index < output_states.size(); ++index) {
        auto& output = output_states[index];
        if (::access(kBrightnessPaths[index], F_OK) != 0) continue;
        any_available = true;
        if (!read_value(kBrightnessPaths[index], &output.previous_value)) {
            SLOGI("ExtPort read failed: %s", kBrightnessPaths[index]);
            restore_locked();
            return false;
        }
        if (output.previous_value > 0) continue;
        output.restore_needed = true;
        if (!write_value(kBrightnessPaths[index], 1)) {
            SLOGI("ExtPort enable failed: %s", kBrightnessPaths[index]);
            restore_locked();
            return false;
        }
    }
    if (!any_available) {
        SLOGI("ExtPort no 5V output available");
        restore_locked();
        return false;
    }

    for (std::size_t index = 0; index < output_states.size(); ++index) {
        int value = 0;
        if (::access(kBrightnessPaths[index], F_OK) != 0) continue;
        if (!read_value(kBrightnessPaths[index], &value) || value <= 0) {
            SLOGI("ExtPort readback failed: %s", kBrightnessPaths[index]);
            restore_locked();
            return false;
        }
    }
    active = true;
    usleep(kPowerSettleUs);
    SLOGI("ExtPort enabled: EXT5V/GROVE5V (settle=%uus)", kPowerSettleUs);
    return true;
}

void restore() noexcept
{
    std::lock_guard<std::mutex> lock(output_mutex);
    restore_locked();
}

}  // namespace cp0_lora_ext_power_controller

// Amalgamated from cp0_lora_pi4io_controller.cpp.

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <unistd.h>

#include "pw_i2c/initiator.h"
#include "pw_i2c_linux/initiator.h"
#include "pw_result/result.h"
#include "pw_status/status.h"

#include "lora/cp0_lora_pi4io_registers.hpp"

namespace cp0_lora_pi4io_controller {
namespace {

constexpr int I2C_BUS           = 1;
constexpr int SDA_GPIO          = 2;
constexpr int SCL_GPIO          = 3;
constexpr uint8_t I2C_ADDRESS   = 0x43;
constexpr auto OPERATION_BUDGET = std::chrono::milliseconds(1200);

char status_text[160]  = "I2C 0x43 not checked";
std::mutex controller_mutex;
std::atomic<bool> stop_requested{false};
std::optional<AntennaSnapshot> saved_registers;
bool antenna_active = false;

using Deadline = std::chrono::steady_clock::time_point;

bool should_stop(const Deadline& deadline)
{
    return stop_requested.load(std::memory_order_acquire) || std::chrono::steady_clock::now() >= deadline;
}

// Bus sessions hand out a pw::i2c::Initiator so the register protocol runs
// through Pigweed's I2C stack (pw_i2c_linux on the device). The factory is a
// pointer so tests can substitute a fake initiator and drive the snapshot /
// restore / cancellation logic without any hardware; everything below the
// factory is pure protocol code.
using InitiatorPtr = std::unique_ptr<pw::i2c::Initiator>;
InitiatorPtr default_open_bus(const char* path);
InitiatorPtr (*open_bus_factory)(const char* path) = default_open_bus;

// pw_i2c_linux owns the bus descriptor and serializes transactions. The
// address is carried by each Initiator message, so no raw i2c-dev ioctl is
// needed here.
InitiatorPtr default_open_bus(const char* path)
{
    pw::Result<int> fd = pw::i2c::LinuxInitiator::OpenI2cBus(path);
    if (!fd.ok()) {
        snprintf(status_text, sizeof(status_text), "open %s failed (status=%d), SDA:%d SCL:%d", path,
                 static_cast<int>(fd.status().code()), SDA_GPIO, SCL_GPIO);
        return nullptr;
    }
    return std::make_unique<pw::i2c::LinuxInitiator>(*fd);
}

bool probe(m5::PI4IOE5V6408_Class& pi4io)
{
    // begin() reads the ID register: a failing transfer means the expander
    // did not acknowledge its address on the bus.
    if (!pi4io.begin()) {
        snprintf(status_text, sizeof(status_text), "I2C 0x%02X not found on /dev/i2c-%d (SDA:%d SCL:%d)", I2C_ADDRESS,
                 I2C_BUS, SDA_GPIO, SCL_GPIO);
        return false;
    }
    snprintf(status_text, sizeof(status_text), "I2C 0x%02X found on /dev/i2c-%d (SDA:%d SCL:%d)", I2C_ADDRESS, I2C_BUS,
             SDA_GPIO, SCL_GPIO);
    return true;
}

bool restore(m5::PI4IOE5V6408_Class& pi4io)
{
    if (!saved_registers) return true;
    if (!restore_antenna(pi4io, *saved_registers)) return false;
    saved_registers.reset();
    return true;
}

bool initialize(m5::PI4IOE5V6408_Class& pi4io, const Deadline& deadline)
{
    const auto original = read_antenna_snapshot(pi4io);
    if (!original.ok()) {
        snprintf(status_text, sizeof(status_text), "I2C IO snapshot failed at 0x%02X status=%d", I2C_ADDRESS,
                 static_cast<int>(original.status().code()));
        return false;
    }

    saved_registers = *original;
    const char* failed_register = "";
    const auto status = enable_antenna(pi4io, *original, [&] { return should_stop(deadline); }, failed_register);
    if (!status.ok()) {
        if (status.IsCancelled())
            snprintf(status_text, sizeof(status_text), "I2C IO init cancelled");
        else
            snprintf(status_text, sizeof(status_text), "I2C IO write %s failed at 0x%02X status=%d",
                     failed_register, I2C_ADDRESS, static_cast<int>(status.code()));
        (void)restore(pi4io);
        return false;
    }

    antenna_active = true;
    snprintf(status_text, sizeof(status_text), "I2C IO init ok P0=HIGH");
    return true;
}

}  // namespace

bool scan_and_initialize()
{
    std::lock_guard<std::mutex> lock(controller_mutex);
    if (antenna_active) return true;
    const Deadline deadline = std::chrono::steady_clock::now() + OPERATION_BUDGET;
    if (should_stop(deadline)) {
        snprintf(status_text, sizeof(status_text), "I2C IO init cancelled");
        return false;
    }
    InitiatorPtr initiator = open_bus_factory("/dev/i2c-1");
    if (!initiator) return false;
    m5::PI4IOE5V6408_Class pi4io(*initiator, I2C_ADDRESS);
    if (should_stop(deadline) || !probe(pi4io)) return false;
    if (!restore(pi4io)) {
        snprintf(status_text, sizeof(status_text), "I2C IO restore failed at 0x%02X", I2C_ADDRESS);
        return false;
    }
    return initialize(pi4io, deadline);
}

void request_stop() noexcept
{
    stop_requested.store(true, std::memory_order_release);
}

void clear_stop() noexcept
{
    stop_requested.store(false, std::memory_order_release);
}

void shutdown()
{
    std::lock_guard<std::mutex> lock(controller_mutex);
    antenna_active = false;
    if (!saved_registers) return;
    InitiatorPtr initiator = open_bus_factory("/dev/i2c-1");
    if (!initiator) return;
    m5::PI4IOE5V6408_Class pi4io(*initiator, I2C_ADDRESS);
    if (restore(pi4io)) {
        snprintf(status_text, sizeof(status_text), "I2C IO state restored");
    } else {
        snprintf(status_text, sizeof(status_text), "I2C IO restore failed at 0x%02X", I2C_ADDRESS);
    }
}

const char* status()
{
    return status_text;
}

void set_status(const char* text)
{
    std::lock_guard<std::mutex> lock(controller_mutex);
    snprintf(status_text, sizeof(status_text), "%s", text ? text : "");
}

}  // namespace cp0_lora_pi4io_controller
