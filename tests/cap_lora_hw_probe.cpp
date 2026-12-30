// Hardware bring-up probe for the Cap LoRa-1262 on CardputerZero/CardputerQ.
// Not registered with CTest: it talks to the real SPI/GPIO device and must be
// run on the target board (root or with the package udev rules).
//
//   adb push build/cross/cap_lora_hw_probe /tmp/
//   adb shell 'echo arduino | sudo -S -p "" /tmp/cap_lora_hw_probe --region EU_868 --seconds 15 --reply-ping'

#include "lora/cap_lora_1262.hpp"

#include <spdlog/spdlog.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <unistd.h>

namespace {

bool starts_with(std::string_view text, std::string_view prefix)
{
    return text.size() >= prefix.size() && text.substr(0, prefix.size()) == prefix;
}

std::string reply_to_ping(const std::string& payload)
{
    const auto last_comma = payload.rfind(',');
    const std::string seq = last_comma == std::string::npos ? std::string("0") : payload.substr(last_comma + 1);
    return "PONG,CPQ," + seq;
}

}  // namespace

int main(int argc, char** argv)
{
    std::string region = "EU_868";
    double seconds     = 10.0;
    std::string send_text;
    bool reply_ping = false;
    bool verbose    = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--region") == 0 && i + 1 < argc) region = argv[++i];
        else if (std::strcmp(argv[i], "--seconds") == 0 && i + 1 < argc) seconds = std::atof(argv[++i]);
        else if (std::strcmp(argv[i], "--send") == 0 && i + 1 < argc) send_text = argv[++i];
        else if (std::strcmp(argv[i], "--reply-ping") == 0) reply_ping = true;
        else if (std::strcmp(argv[i], "--verbose") == 0) verbose = true;
        else {
            std::fprintf(stderr,
                         "usage: %s [--region CODE] [--seconds N] [--send TEXT] [--reply-ping] [--verbose]\n",
                         argv[0]);
            return 2;
        }
    }
    spdlog::set_level(verbose ? spdlog::level::debug : spdlog::level::info);
    const auto settings = cap_lora::radio_settings_for_code(region);
    if (!settings.preset()) {
        std::fprintf(stderr, "probe: unknown or unusable region '%s'\n", region.c_str());
        return 2;
    }

    cap_lora::CapLoRa1262 radio;
    const bool init_ok = radio.initialize(settings);
    cap_lora::LoraInfo info{};
    radio.get_info(&info, false);
    std::printf("PROBE init=%d hw_ready=%d spi='%s' freq=%.3f sf=%u bw=%.1f pwr=%d diag='%s'\n", init_ok ? 1 : 0,
                info.hw_ready, info.spi_device, info.frequency_mhz, static_cast<unsigned>(info.spreading_factor),
                info.bandwidth_khz, static_cast<int>(info.output_power_dbm), info.diag);
    if (!init_ok) {
        radio.shutdown();
        return 1;
    }
    std::fflush(stdout);

    bool sent_once = send_text.empty();
    const auto deadline = cap_lora::LoraDutyCycle::Clock::now() +
                          std::chrono::milliseconds(static_cast<long long>(seconds * 1000.0));
    while (cap_lora::LoraDutyCycle::Clock::now() < deadline) {
        if (!sent_once) {
            const auto result = radio.msg_send(send_text);
            std::printf("PROBE send='%s' ok=%d status=%d\n", send_text.c_str(), result.ok() ? 1 : 0,
                        static_cast<int>(result.ok() ? 0 : result.status().code()));
            std::fflush(stdout);
            sent_once = true;
        }
        radio.exec_poll();
        const auto received = radio.msg_poll();
        if (received.ok()) {
            std::printf("PROBE RX '%s'\n", received->c_str());
            std::fflush(stdout);
            if (reply_ping && starts_with(*received, "PING,")) {
                const std::string reply = reply_to_ping(*received);
                const auto result = radio.msg_send(reply);
                std::printf("PROBE reply='%s' ok=%d status=%d\n", reply.c_str(), result.ok() ? 1 : 0,
                            static_cast<int>(result.ok() ? 0 : result.status().code()));
                std::fflush(stdout);
                radio.exec_poll();
            }
        }
        usleep(20000);
    }
    radio.get_info(&info, true);
    std::printf("PROBE done rx=%llu tx=%llu\n", static_cast<unsigned long long>(info.rx_count),
                static_cast<unsigned long long>(info.tx_count));
    radio.shutdown();
    return 0;
}
