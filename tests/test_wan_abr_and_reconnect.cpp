#include "codec/decoder.hpp"
#include "codec/encoder.hpp"
#include "core/session_host.hpp"
#include "core/session_viewer.hpp"
#include "core/wan_abr_controller.hpp"
#include "net/network_utils.hpp"
#include "net/quic_transport.hpp"
#include "net/tls_context.hpp"
#include "net/trust_store.hpp"
#include "net/wan_config.hpp"
#include "net/wan_udp_mux.hpp"
#include "platform/interfaces.hpp"

#include <asio/io_context.hpp>
#include <gtest/gtest.h>
#include <net/if.h>
#include <sys/stat.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <future>
#include <ios>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace lanremote {
namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

class TempDir {
public:
    TempDir()
        : path(std::filesystem::temp_directory_path() / ("lanremote-t015-" + generateRandomHex(12))) {
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
    const std::filesystem::path path;
};

bool hasIdrNalu(const std::vector<std::uint8_t>& data) {
    for (std::size_t i = 0; i + 3 < data.size(); ++i) {
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1 && (data[i + 3] & 0x1f) == 5) {
            return true;
        }
    }
    return false;
}

RawVideoFrame makeAnimatedFrame(int width, int height, int index) {
    RawVideoFrame frame{static_cast<std::int64_t>(index) * 16'667, width, height, PixelFormat::BGRA,
                        std::vector<std::uint8_t>(static_cast<std::size_t>(width) * height * 4)};
    const int boxX = (index * 6) % (width - 140);
    const int boxY = 40 + ((index * 3) % (height - 140));
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const auto off = static_cast<std::size_t>((y * width + x) * 4);
            const bool inBox = x >= boxX && x < boxX + 140 && y >= boxY && y < boxY + 100;
            if (inBox) {
                frame.data[off] = static_cast<std::uint8_t>((x * 5 + y * 3) & 0xff);
                frame.data[off + 1] = static_cast<std::uint8_t>((x * 2 + 120) & 0xff);
                frame.data[off + 2] = static_cast<std::uint8_t>((y * 4 + 80) & 0xff);
            } else {
                frame.data[off] = static_cast<std::uint8_t>(40 + (y * 120) / height);
                frame.data[off + 1] = static_cast<std::uint8_t>(50 + (x * 120) / width);
                frame.data[off + 2] = static_cast<std::uint8_t>(60 + ((x + y) % 64));
            }
            frame.data[off + 3] = 255;
        }
    }
    return frame;
}

RawVideoFrame makeHighEntropyAnimatedFrame(int width, int height, int index) {
    RawVideoFrame frame{static_cast<std::int64_t>(index) * 33'333, width, height, PixelFormat::BGRA,
                        std::vector<std::uint8_t>(static_cast<std::size_t>(width) * height * 4)};
    // Keep a static high-detail textured desktop background (~75% of the frame) so intra cost stays
    // high and x264 scenecut never fires spurious IDR frames, while updating a 25% high-entropy region
    // each frame so the stream requires >6 Mbps lossless and clearly exercises ABR rate reduction.
    const int activeX0 = width / 4;
    const int activeX1 = (width * 3) / 4;
    const int activeY0 = height / 4;
    const int activeY1 = (height * 3) / 4;
    auto hashPixel = [](std::uint32_t x, std::uint32_t y, std::uint32_t seed) noexcept -> std::uint32_t {
        std::uint32_t h = (x * 374761393u) ^ (y * 668265263u) ^ (seed * 2246822519u);
        h = (h ^ (h >> 13)) * 1274126177u;
        return h ^ (h >> 16);
    };
    for (int y = 0; y < height; ++y) {
        const int by = y & ~1;
        for (int x = 0; x < width; ++x) {
            const int bx = x & ~1;
            const auto off = static_cast<std::size_t>((y * width + x) * 4);
            const bool active = x >= activeX0 && x < activeX1 && y >= activeY0 && y < activeY1;
            const std::uint32_t h = hashPixel(static_cast<std::uint32_t>(bx),
                                              static_cast<std::uint32_t>(by),
                                              active ? static_cast<std::uint32_t>(index + 1) : 0u);
            frame.data[off] = static_cast<std::uint8_t>(h & 0xffu);
            frame.data[off + 1] = static_cast<std::uint8_t>((h >> 8) & 0xffu);
            frame.data[off + 2] = static_cast<std::uint8_t>((h >> 16) & 0xffu);
            frame.data[off + 3] = 255;
        }
    }
    return frame;
}

TEST(WanAbrController, HighRttInFlightBytesAllowBitrateRecovery) {
    Clock::time_point now{};
    WanAbrConfig config;
    WanAbrController abr(config, [&] { return now; });
    TransportMetrics metrics{TransportKind::WanQuicIpv4, 150.0, 0.05, 20'000'000, 192 * 1024, 256 * 1024};
    abr.sample(metrics);
    now += config.drop_hold;
    const auto reduced = abr.sample(metrics).bitrate_kbps;
    ASSERT_LT(reduced, config.initial_bitrate_kbps);

    metrics.loss_rate = 0;
    now += config.sample_interval;
    abr.sample(metrics);
    now += config.ramp_hold;
    EXPECT_EQ(abr.sample(metrics).bitrate_kbps, reduced); // Legacy queue is over half full.

    metrics.in_flight_packets = 9;
    now += config.sample_interval;
    EXPECT_EQ(abr.sample(metrics).bitrate_kbps, reduced);
    now += config.ramp_hold;
    EXPECT_GT(abr.sample(metrics).bitrate_kbps, reduced);
}

TEST(WanAbrController, LocalQueueRequiresContinuousPressure) {
    Clock::time_point now{};
    WanAbrConfig config;
    config.sample_interval = 200ms;
    WanAbrController abr(config, [&] { return now; });
    TransportMetrics metrics{TransportKind::WanQuicIpv4};
    metrics.local_unsent_packets = 2;
    for (int i = 0; i < 5; ++i) {
        EXPECT_FALSE(abr.sample(metrics).bitrate_changed); // No byte metric.
        now += 200ms;
    }
    metrics.local_unsent_packets = 1;
    metrics.local_unsent_bytes = config.local_queue_drop_bytes + 1;
    EXPECT_FALSE(abr.sample(metrics).bitrate_changed);
    now += 400ms;
    metrics.local_unsent_bytes = 0;
    EXPECT_FALSE(abr.sample(metrics).bitrate_changed);
    now += 200ms;
    metrics.local_unsent_bytes = config.local_queue_drop_bytes + 1;
    for (auto elapsed = 0ms; elapsed < config.queue_drop_hold; elapsed += 200ms) {
        EXPECT_FALSE(abr.sample(metrics).bitrate_changed);
        now += 200ms;
    }
    EXPECT_TRUE(abr.sample(metrics).bitrate_changed);
    EXPECT_LT(abr.bitrateKbps(), config.initial_bitrate_kbps);
    metrics.local_unsent_packets = 2;
    metrics.local_unsent_bytes = 1;
    now += config.queue_drop_hold;
    EXPECT_TRUE(abr.sample(metrics).bitrate_changed);
}

TEST(WanAbrController, RelayGrantBoundsStartupAndProbes) {
    TransportMetrics metrics{TransportKind::WanQuicRelay};
    EXPECT_EQ(relayBitrateLimit(metrics, 25000), 25000);
    metrics.relay_max_kbps = 8000;
    EXPECT_EQ(relayBitrateLimit(metrics, 4000), 4000);
    Clock::time_point now{};
    WanAbrConfig config;
    config.min_bitrate_kbps = 1200;
    config.max_bitrate_kbps = relayBitrateLimit(metrics, 15000);
    WanAbrController abr(config, [&] { return now; });
    EXPECT_EQ(abr.bitrateKbps(), 6800);
    abr.setMaxBitrateKbps(relayBitrateLimit(metrics, 25000));
    for (int i = 0; i < 5; ++i) {
        now += config.ramp_hold;
        EXPECT_EQ(abr.sample(metrics).bitrate_kbps, 6800);
    }
    metrics.relay_max_kbps = 1000;
    EXPECT_EQ(relayBitrateLimit(metrics, 25000), 1200);
    metrics.kind = TransportKind::WanQuicIpv4;
    EXPECT_EQ(relayBitrateLimit(metrics, 25000), 25000);
}

TEST(WanAbrController, DropsFastRampsSlowAndRespectsCooldowns) {
    auto now = Clock::time_point{100s};
    WanAbrController abr({}, [&] { return now; });

    // LAN must be completely bypassed with zero intervention.
    TransportMetrics lanMetrics{TransportKind::LanTls, 120.0, 0.25, 100'000, 999999, 100000};
    const auto lanDecision = abr.sample(lanMetrics);
    EXPECT_FALSE(lanDecision.active);
    EXPECT_EQ(abr.bitrateKbps(), 8000);

    // Establish healthy baseline RTT = 25 ms over WAN.
    TransportMetrics healthy{TransportKind::WanQuicIpv4, 25.0, 0.0, 20'000'000, 1024, 65536};
    auto d = abr.sample(healthy);
    EXPECT_TRUE(d.active);
    EXPECT_EQ(d.bitrate_kbps, 8000);
    EXPECT_FALSE(d.bitrate_changed);

    // 1.5s burst loss must NOT drop yet.
    TransportMetrics lossy{TransportKind::WanQuicIpv4, 28.0, 0.05, 20'000'000, 4096, 65536};
    for (int i = 0; i < 4; ++i) {
        now += 500ms;
        d = abr.sample(lossy);
    }
    // First lossy sample starts timer at +500ms; +1000, +1500, +2000 -> elapsed 1500ms < 2000ms.
    EXPECT_EQ(d.bitrate_kbps, 8000);

    // At 2.0s of sustained >2% loss -> drops 25%~30% immediately.
    now += 500ms;
    d = abr.sample(lossy);
    EXPECT_TRUE(d.bitrate_changed);
    EXPECT_LE(d.bitrate_kbps, 6000);
    EXPECT_GE(d.bitrate_kbps, 5600);
    const int afterDrop = d.bitrate_kbps;

    // Sustained RTT inflation (> base + 45ms) also drops after 2s.
    TransportMetrics rttSpike{TransportKind::WanQuicIpv4, 80.0, 0.0, 20'000'000, 4096, 65536};
    for (int i = 0; i < 4; ++i) {
        now += 500ms;
        d = abr.sample(rttSpike);
    }
    EXPECT_LT(d.bitrate_kbps, afterDrop);

    // Push bitrate below 3500 kbps and hold 6s -> downscale to 1080p.
    TransportMetrics tightPacing{TransportKind::WanQuicIpv4, 25.0, 0.04, 2'000'000, 32768, 65536};
    for (int i = 0; i < 16; ++i) {
        now += 500ms;
        d = abr.sample(tightPacing);
    }
    EXPECT_LT(d.bitrate_kbps, 3500);
    EXPECT_GE(d.bitrate_kbps, 1500);
    // Hold below 3500 kbps for 6s to trigger 1080p downscale.
    for (int i = 0; i < 12 && !abr.isDownscaled(); ++i) {
        now += 500ms;
        d = abr.sample(tightPacing);
    }
    EXPECT_TRUE(abr.isDownscaled());
    EXPECT_EQ(d.recommended_max_width, 1920);
    EXPECT_EQ(d.recommended_max_height, 1080);

    // Recovery: 7.5s healthy must NOT ramp yet; 8.0s healthy ramps +15%.
    const int lowBitrate = abr.bitrateKbps();
    now += 500ms;
    d = abr.sample(healthy); // Starts healthy timer.
    EXPECT_EQ(d.bitrate_kbps, lowBitrate);
    for (int i = 0; i < 15; ++i) {
        now += 500ms;
        d = abr.sample(healthy);
    }
    EXPECT_EQ(d.bitrate_kbps, lowBitrate);
    now += 500ms;
    d = abr.sample(healthy); // 8.0s elapsed -> +15% ramp!
    EXPECT_TRUE(d.bitrate_changed);
    EXPECT_GT(d.bitrate_kbps, lowBitrate);

    // Continue healthy until bitrate exceeds 6000 kbps and stays > 6000 for 15s -> restores 2K.
    for (int i = 0; i < 200 && abr.isDownscaled(); ++i) {
        now += 500ms;
        d = abr.sample(healthy);
    }
    EXPECT_FALSE(abr.isDownscaled());
    EXPECT_EQ(d.recommended_max_width, 2560);
    EXPECT_EQ(d.recommended_max_height, 1440);
    EXPECT_LE(d.bitrate_kbps, 14000);

    // Verify coarse-grained bitrate changes enforce >= 10s cooldown.
    WanAbrController coarse({}, [&] { return now; });
    coarse.setCoarseMode(true);
    now += 500ms;
    coarse.sample(healthy);
    int tierChanges = 0;
    for (int i = 0; i < 16; ++i) { // 8 seconds of sustained loss -> at most 1 coarse tier change.
        now += 500ms;
        if (coarse.sample(lossy).bitrate_changed) {
            ++tierChanges;
        }
    }
    EXPECT_LE(tierChanges, 1);
}

TEST(WanAbrController, AppLimitedIdleDoesNotFalseTriggerPacingDropAndCanRecover) {
    auto now = Clock::time_point{};
    WanAbrController abr({}, [&] { return now; });
    TransportMetrics metrics{TransportKind::WanQuicIpv4, 25.0, 0.0, 1'000'000, 0, 65536};
    int minimum = abr.bitrateKbps();
    for (int i = 0; i <= 20; ++i, now += 500ms) {
        minimum = std::min(minimum, abr.sample(metrics, true).bitrate_kbps);
    }
    EXPECT_EQ(minimum, 8000);
    const int beforeLoss = abr.bitrateKbps();

    metrics.loss_rate = 0.08;
    for (int i = 0; i <= 4; ++i, now += 500ms) abr.sample(metrics, true);
    EXPECT_LT(abr.bitrateKbps(), beforeLoss);
    const int afterLoss = abr.bitrateKbps();
    metrics.loss_rate = 0.0;
    metrics.smoothed_rtt_ms = 90.0;
    for (int i = 0; i <= 4; ++i, now += 500ms) abr.sample(metrics, true);
    EXPECT_LT(abr.bitrateKbps(), afterLoss);
    const int afterCongestion = abr.bitrateKbps();

    metrics.smoothed_rtt_ms = 25.0;
    for (int i = 0; i <= 16; ++i, now += 500ms) abr.sample(metrics, true);
    EXPECT_GT(abr.bitrateKbps(), afterCongestion);
    EXPECT_DOUBLE_EQ(abr.baseRttMs(), 25.0);
}

TEST(WanAbrController, ClarityModeReducesFpsBeforeBlurryDownscaleAndRespectsUserCeiling) {
    auto now = Clock::time_point{};
    WanAbrConfig config;
    config.initial_bitrate_kbps = 6000;
    config.max_bitrate_kbps = 8000;
    config.downscale_threshold_kbps = 2000;
    WanAbrController abr(config, [&] { return now; });
    WanAbrController smooth(config, [&] { return now; });
    smooth.setQualityMode(VideoQualityMode::Smooth);
    const TransportMetrics healthy{TransportKind::WanQuicRelay, 25.0, 0.0, 1'000'000, 0, 65536};
    auto lossy = healthy;
    lossy.loss_rate = 0.05;
    EXPECT_EQ(abr.sample(healthy, true).recommended_max_fps, 60);
    smooth.sample(healthy, true);
    auto decision = abr.sample(healthy, true);
    for (int i = 0; i < 13; ++i) {
        now += 500ms;
        decision = abr.sample(lossy, true);
        const auto smoothDecision = smooth.sample(lossy, true);
        if (i == 4) EXPECT_EQ(decision.recommended_max_fps, 30);
        EXPECT_EQ(smoothDecision.recommended_max_fps, 60);
    }
    EXPECT_EQ(decision.recommended_max_fps, 20);
    EXPECT_EQ(decision.recommended_max_height, 1440);
    EXPECT_GT(decision.bitrate_kbps, 2000);
    for (int i = 0; i < 14; ++i) {
        now += 500ms;
        decision = abr.sample(healthy, true);
        smooth.sample(healthy, true);
    }
    EXPECT_FALSE(abr.isDownscaled());
    EXPECT_TRUE(smooth.isDownscaled());

    const int beforeRaise = abr.bitrateKbps();
    abr.setMaxBitrateKbps(25000);
    now += 500ms;
    EXPECT_GT(abr.sample(healthy, true).bitrate_kbps, beforeRaise);
    for (int i = 0; i < 19; ++i) {
        now += 8s;
        decision = abr.sample(healthy, true);
    }
    EXPECT_EQ(decision.bitrate_kbps, 25000);
    abr.setMaxBitrateKbps(8000);
    EXPECT_EQ(abr.bitrateKbps(), 8000);
    EXPECT_DOUBLE_EQ(abr.baseRttMs(), 25.0);

    WanAbrController coarse(config, [&] { return now; });
    coarse.setMaxBitrateKbps(25000);
    coarse.setCoarseMode(true);
    std::optional<Clock::time_point> lastChange;
    unsigned changes{};
    int previous = coarse.bitrateKbps();
    for (int i = 0; i < 40; ++i, now += 500ms) {
        const auto step = coarse.sample(lossy, true);
        if (!step.bitrate_changed) continue;
        if (lastChange) EXPECT_GE(now - *lastChange, 10s);
        EXPECT_LT(step.bitrate_kbps, previous);
        EXPECT_GE(step.bitrate_kbps, config.min_bitrate_kbps);
        lastChange = now;
        previous = step.bitrate_kbps;
        ++changes;
    }
    EXPECT_GE(changes, 2u);
    EXPECT_EQ(WanAbrController::snapToCoarseTier(14500), 14000);
    EXPECT_EQ(WanAbrController::snapToCoarseTier(22000), 20000);
}

TEST(EncoderAbr, BitrateUpdateAvoidsIdrStorm) {
    // 1. Verify libx264 live bitrate update produces zero extra IDR frames and respects WAN 1.25x VBV.
    EncoderConfig swConfig{640, 360, 30, 6000, PixelFormat::BGRA, ColorMatrix::Bt709, 640, 360, true, "libx264"};
    Encoder swEncoder(swConfig);
    EXPECT_EQ(swEncoder.backendName(), "libx264");
    EXPECT_TRUE(swEncoder.supportsLiveBitrateUpdate());

    std::size_t keyframeCount = 0;
    std::size_t highBitrateBytes = 0;
    std::size_t lowBitrateBytes = 0;
    std::size_t maxLowFrameBytes = 0;
    Decoder decoder(std::nullopt);

    for (int i = 0; i < 60; ++i) {
        if (i == 20) {
            EXPECT_TRUE(swEncoder.updateBitrate(2000));
        } else if (i == 40) {
            EXPECT_TRUE(swEncoder.updateBitrate(1500));
        }
        auto packets = swEncoder.encode(makeHighEntropyAnimatedFrame(640, 360, i), false);
        for (const auto& pkt : packets) {
            if (i > 0 && (pkt.is_keyframe || hasIdrNalu(pkt.data))) {
                ++keyframeCount;
            }
            if (i >= 5 && i < 20) {
                highBitrateBytes += pkt.data.size();
            } else if (i >= 45 && i < 60) {
                lowBitrateBytes += pkt.data.size();
                maxLowFrameBytes = std::max(maxLowFrameBytes, pkt.data.size());
            }
            auto decoded = decoder.decode(pkt);
            EXPECT_FALSE(decoded.empty());
        }
    }
    EXPECT_EQ(keyframeCount, 0u);
    EXPECT_LT(lowBitrateBytes, highBitrateBytes / 2);
    // WAN 1.25x VBV at 1500 kbps (buffer = 750 kbit = ~93 KB) prevents massive single-frame spikes.
    EXPECT_LT(maxLowFrameBytes, 64u * 1024u);

    // 2. Verify default platform encoder initializes cleanly with wan_mode = true.
    Encoder hwOrDefault({640, 360, 30, 8000, PixelFormat::BGRA, ColorMatrix::Bt709, 640, 360, true});
    const bool updated = hwOrDefault.updateBitrate(4000);
    EXPECT_EQ(updated, hwOrDefault.supportsLiveBitrateUpdate());
    auto encoded = hwOrDefault.encode(makeAnimatedFrame(640, 360, 0), true);
    auto flushed = hwOrDefault.flush();
    EXPECT_FALSE(encoded.empty() && flushed.empty());
}

TEST(WanConfigStore, AtomicWrite0600AndSymlinkSafety) {
    TempDir tmp;
    WanConfigStore store(tmp.path);

    WanConfig cfg;
    cfg.enabled = true;
    cfg.signal_host = "203.0.113.10";
    cfg.signal_port = 17891;
    cfg.signal_aux_port = 17892;
    cfg.signal_ipv6_host = "2001:db8::10";
    cfg.psk_hex = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    cfg.access_policy = "trusted_only";
    cfg.bypass_tun_proxy = true;
    cfg.prevent_sleep_on_wan = true;
    cfg.recent_wan_peers.push_back({"Office-Ubuntu", "ABC-DEF-GHJK",
        "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "192.168.1.25", 17890, 1700000000});

    store.save(cfg);

    struct stat st{};
    ASSERT_EQ(::lstat(store.path().c_str(), &st), 0);
    EXPECT_TRUE(S_ISREG(st.st_mode));
    EXPECT_EQ(st.st_mode & 0777, 0600);

    const auto loaded = store.load();
    EXPECT_TRUE(loaded.enabled);
    EXPECT_EQ(loaded.signal_host, cfg.signal_host);
    EXPECT_EQ(loaded.signal_port, 17891);
    EXPECT_EQ(loaded.signal_aux_port, 17892);
    EXPECT_EQ(loaded.signal_ipv6_host, cfg.signal_ipv6_host);
    EXPECT_EQ(loaded.psk_hex, cfg.psk_hex);
    EXPECT_EQ(loaded.access_policy, "trusted_only");
    EXPECT_TRUE(loaded.bypass_tun_proxy);
    EXPECT_TRUE(loaded.prevent_sleep_on_wan);
    ASSERT_EQ(loaded.recent_wan_peers.size(), 1u);
    EXPECT_EQ(loaded.recent_wan_peers[0].short_id, "ABC-DEF-GHJK");

    signal::Key parsedKey{};
    EXPECT_TRUE(WanConfigStore::parsePskHex(loaded.psk_hex, parsedKey));
    EXPECT_EQ(parsedKey[0], 0x01);
    EXPECT_EQ(parsedKey[31], 0xef);
    EXPECT_FALSE(WanConfigStore::parsePskHex("short", parsedKey));

    // Device card round-trip.
    const auto cardText = WanConfigStore::formatDeviceCard(
        "ABC-DEF-GHJK", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "My Mac");
    const auto parsedCard = WanConfigStore::parseDeviceCard(cardText);
    ASSERT_TRUE(parsedCard.has_value());
    EXPECT_EQ(parsedCard->fingerprint, "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
    EXPECT_EQ(parsedCard->name, "My Mac");

    // Wrong file mode -> safe default fallback.
    ASSERT_EQ(::chmod(store.path().c_str(), 0644), 0);
    EXPECT_FALSE(store.load().enabled);

    // Corrupt JSON with 0600 -> safe default fallback.
    ASSERT_EQ(::chmod(store.path().c_str(), 0600), 0);
    {
        std::ofstream corrupt(store.path(), std::ios::trunc);
        corrupt << "{not valid json";
    }
    EXPECT_FALSE(store.load().enabled);

    // Symlink target -> load returns defaults and save refuses to follow symlink.
    const auto victim = tmp.path / "victim.json";
    {
        std::ofstream out(victim);
        out << "{\"enabled\":true}\n";
    }
    ASSERT_EQ(::chmod(victim.c_str(), 0600), 0);
    std::filesystem::remove(store.path());
    std::filesystem::create_symlink(victim, store.path());
    EXPECT_FALSE(store.load().enabled);
    EXPECT_THROW(store.save(cfg), std::runtime_error);
}

TEST(WanUdpMux, PhysicalInterfaceSelectionAndSafeFallback) {
    const unsigned upRun = static_cast<unsigned>(IFF_UP | IFF_RUNNING);
    const std::vector<NetworkInterface> interfaces{
        {"utun4", "198.18.0.1", upRun | IFF_POINTOPOINT, "255.254.0.0"},
        {"Meta", "198.18.0.1", upRun, "255.254.0.0"},
        {"docker0", "172.17.0.1", upRun, "255.255.0.0"},
        {"veth1234", "172.17.0.2", upRun, "255.255.0.0"},
        {"br-abc", "172.18.0.1", upRun, "255.255.0.0"},
        {"virbr0", "192.168.122.1", upRun, "255.255.255.0"},
        {"awdl0", "169.254.1.2", upRun, "255.255.0.0"},
        {"llw0", "169.254.1.3", upRun, "255.255.0.0"},
        {"anpi0", "169.254.1.4", upRun, "255.255.0.0"},
        {"en0", "192.168.1.100", upRun, "255.255.255.0"},
    };
    EXPECT_EQ(primaryPhysicalInterfaceName(interfaces), "en0");

    // Nonexistent interface -> must safely fall back to unbound working socket without throwing.
    asio::io_context io;
    WanUdpMuxOptions badIf;
    badIf.bypass_tun_proxy = true;
    badIf.bind_interface = "nonexistent_nic9";
    WanUdpMux fallbackMux(io, badIf);
    EXPECT_GT(fallbackMux.localPortV4(), 0u);
    EXPECT_FALSE(fallbackMux.isBoundToPhysicalInterface());
    EXPECT_TRUE(fallbackMux.boundInterface().empty());

    // Auto-detect physical interface bind must never throw.
    WanUdpMuxOptions autoIf;
    autoIf.bypass_tun_proxy = true;
    WanUdpMux autoMux(io, autoIf);
    EXPECT_GT(autoMux.localPortV4(), 0u);
}

class FakeReconnectCapturer final : public IScreenCapturer {
public:
    std::vector<DisplayInfo> displays() const override {
        return {{1, "Wayland-Portal-1", 640, 360, 1.0f, true}};
    }
    void start(std::uint32_t, unsigned, FrameCallback callback) override {
        stop();
        running_ = true;
        worker_ = std::jthread([this, cb = std::move(callback)](std::stop_token stop) {
            int idx = 0;
            while (!stop.stop_requested() && running_) {
                cb(makeAnimatedFrame(640, 360, idx++));
                std::this_thread::sleep_for(30ms);
            }
        });
    }
    void stop() override {
        running_ = false;
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
    }
    void endSession() noexcept override {
        end_session_calls.fetch_add(1);
    }

    std::atomic<int> end_session_calls{0};

private:
    std::atomic<bool> running_{false};
    std::jthread worker_;
};

class NullInjector final : public IInputInjector {
public:
    void injectMouse(const MouseEvent&) override {}
    void injectKey(const KeyEvent&) override {}
};

TEST(SessionReconnect, TrustedWanAutoReconnectsAndPreservesPortalSession) {
    TempDir tmp;
    TlsContext hostTls(tmp.path / "host"), viewerTls(tmp.path / "viewer");
    TrustStore hostTrust(tmp.path / "host"), viewerTrust(tmp.path / "viewer");
    hostTrust.remember(viewerTls.getCertFingerprintSha256(), "TrustedViewer");
    viewerTrust.remember(hostTls.getCertFingerprintSha256(), "TrustedHost");

    FakeReconnectCapturer capturer;
    NullInjector injector;
    SessionHost host(capturer, injector, hostTls, hostTrust);
    host.setWanAccessPolicy(WanAccessPolicy::TrustedOnly);
    host.start("123456", "127.0.0.1", 0);

    asio::io_context hostIo;
    auto hostWork = asio::make_work_guard(hostIo);
    WanUdpMux hostMux(hostIo);
    QuicEndpoint hostQuic(hostIo, hostMux, hostTls, {
        [&](PreboundChannels ch) { host.acceptPreboundSession(std::move(ch)); },
        [](const auto&) { return std::optional<std::string>{""}; }
    });
    std::jthread hostThread([&] { hostIo.run(); });

    const auto dialQuic = [&](QuicEndpoint& viewerQuic) {
        auto done = std::make_shared<std::promise<PreboundChannels>>();
        auto fut = done->get_future();
        viewerQuic.connect({asio::ip::address_v4::loopback(), hostMux.localPortV4()},
                           hostTls.getCertFingerprintSha256(),
                           [done](PreboundChannels ch, std::string) { done->set_value(std::move(ch)); });
        if (fut.wait_for(5s) != std::future_status::ready) {
            return PreboundChannels{};
        }
        return fut.get();
    };

    asio::io_context viewerIo1;
    auto viewerWork1 = asio::make_work_guard(viewerIo1);
    WanUdpMux viewerMux1(viewerIo1);
    QuicEndpoint viewerQuic1(viewerIo1, viewerMux1, viewerTls);
    std::jthread viewerThread1([&] { viewerIo1.run(); });

    asio::io_context viewerIo2;
    auto viewerWork2 = asio::make_work_guard(viewerIo2);
    WanUdpMux viewerMux2(viewerIo2);
    QuicEndpoint viewerQuic2(viewerIo2, viewerMux2, viewerTls);
    std::jthread viewerThread2([&] { viewerIo2.run(); });

    std::mutex mu;
    std::condition_variable cv;
    int connectedCount = 0;
    int framesBeforeDrop = 0;
    int framesAfterReconnect = 0;
    bool dropped = false;
    bool sawReconnecting = false;
    bool sawRecovered = false;
    bool disconnected = false;

    ViewerCallbacks cbs;
    cbs.onConnected = [&](std::vector<DisplayInfo>) {
        std::lock_guard lock(mu);
        ++connectedCount;
        cv.notify_all();
    };
    cbs.onReconnecting = [&](int attempt, std::string) {
        std::lock_guard lock(mu);
        if (attempt > 0) sawReconnecting = true;
        else sawRecovered = true;
        cv.notify_all();
    };
    cbs.onFrame = [&](RawVideoFrame) {
        std::lock_guard lock(mu);
        if (!dropped) ++framesBeforeDrop;
        else ++framesAfterReconnect;
        cv.notify_all();
    };
    cbs.onDisconnected = [&](std::string) {
        std::lock_guard lock(mu);
        disconnected = true;
        cv.notify_all();
    };

    auto firstChannels = dialQuic(viewerQuic1);
    ASSERT_TRUE(static_cast<bool>(firstChannels.control));

    SessionViewer viewer(viewerTls, viewerTrust, std::move(cbs));
    ViewerOptions opts;
    opts.host = "127.0.0.1";
    opts.expected_fingerprint = hostTls.getCertFingerprintSha256();
    opts.reconnect_window = 5000ms;
    opts.reconnect_backoffs = {100ms, 200ms, 400ms};
    opts.reconnect_connector = [&](std::stop_token) {
        return dialQuic(viewerQuic2);
    };
    viewer.connect(std::move(opts), firstChannels);

    {
        std::unique_lock lock(mu);
        ASSERT_TRUE(cv.wait_for(lock, 5s, [&] { return connectedCount >= 1 && framesBeforeDrop >= 2; }));
    }

    // Simulate abrupt WAN short disconnect by killing the first QUIC connection.
    {
        std::lock_guard lock(mu);
        dropped = true;
    }
    firstChannels.cancel();

    {
        std::unique_lock lock(mu);
        ASSERT_TRUE(cv.wait_for(lock, 8s, [&] {
            return sawReconnecting && sawRecovered && connectedCount >= 2 && framesAfterReconnect >= 2;
        }));
    }

    EXPECT_FALSE(disconnected);
    // Crucial R006 / T015 invariant: Host MUST NOT destroy the Wayland Portal session on disconnect/reconnect.
    EXPECT_EQ(capturer.end_session_calls.load(), 0);

    viewer.disconnect();
    host.stop();
    // endSession() is called only when Host service itself stops.
    EXPECT_EQ(capturer.end_session_calls.load(), 1);

    viewerWork1.reset();
    viewerIo1.stop();
    viewerWork2.reset();
    viewerIo2.stop();
    hostWork.reset();
    hostIo.stop();
}

} // namespace
} // namespace lanremote
