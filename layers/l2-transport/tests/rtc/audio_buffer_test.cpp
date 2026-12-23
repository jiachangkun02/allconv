#include "transport/rtc.hpp"
#include "opus_packet.hpp"
#include "audio_buffer.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <future>
#include <latch>
#include <stdexcept>

namespace {
using namespace meili::transport;
using namespace std::chrono_literals;
constexpr auto audio = RtcMedia::opus_audio;

RtcBytes packet(unsigned seq, unsigned ssrc = 101, unsigned pt = 111) {
    return testing_detail::opus_packet(seq, 960u * seq, ssrc, pt);
}

void connect(RtcPeer& a, RtcPeer& b) {
    a.add_send_track(audio, 101);
    a.apply_answer(b.answer(a.offer(5s), 5s));
    a.wait_connected(5s);
    b.wait_connected(5s);
    a.wait_track(audio, 5s);
    b.wait_track(audio, 5s);
}

void check_balance(const RtcAudioBufferStats& stats) {
    EXPECT_EQ(stats.accepted, stats.pending + stats.sent + stats.evicted + stats.expired + stats.discarded);
}

TEST(rtc_audio, payload_view_skips_csrc_extension_and_padding) {
    auto wire = packet(0xfedc, 101, 111 | 0x80);
    wire[0] = std::byte{0xb1};
    wire.insert(wire.begin() + 12, {std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4},
        std::byte{0xbe}, std::byte{0xde}, std::byte{}, std::byte{1},
        std::byte{0x10}, std::byte{0x41}, std::byte{}, std::byte{}});
    wire.insert(wire.end(), {std::byte{}, std::byte{2}});
    auto view = parse_rtp(wire);
    EXPECT_TRUE(view.marker);
    EXPECT_EQ(view.payload_type, 111);
    EXPECT_EQ(view.ssrc, 101u);
    EXPECT_EQ(view.sequence, 0xfedcu);
    EXPECT_EQ(view.timestamp, 0xfedcu * 960);
    ASSERT_EQ(view.payload.size(), 3u);
    EXPECT_EQ(view.payload[0], 0xf8);
    EXPECT_EQ(view.payload[2], 0xfe);
    wire.back() = std::byte{6};
    EXPECT_THROW((void)parse_rtp(wire), std::invalid_argument);
    wire.back() = std::byte{};
    EXPECT_THROW((void)parse_rtp(wire), std::invalid_argument);
    wire[19] = std::byte{3};
    EXPECT_THROW((void)parse_rtp(wire), std::invalid_argument);
    wire.resize(17);
    EXPECT_THROW((void)parse_rtp(wire), std::invalid_argument);
    wire.resize(11);
    EXPECT_THROW((void)parse_rtp(wire), std::invalid_argument);
}

TEST(rtc_audio, expires_at_deadline_on_admission_and_before_each_send) {
    detail::AudioBuffer buffer;
    const detail::AudioBuffer::Clock::time_point start{};
    buffer.begin(2, 100ms);
    buffer.push(packet(1), start);
    buffer.push(packet(2), start + 20ms);
    buffer.push(packet(3), start + 100ms);
    EXPECT_EQ(buffer.stats().expired, 1u);
    EXPECT_EQ(buffer.stats().evicted, 0u);
    EXPECT_EQ(buffer.take(start + 119ms), packet(2));
    buffer.complete(true);
    EXPECT_FALSE(buffer.take(start + 200ms));
    EXPECT_FALSE(buffer.stats().active);
    EXPECT_EQ(buffer.stats().expired, 2u);
    EXPECT_EQ(buffer.stats().sent, 1u);
    check_balance(buffer.stats());
}

TEST(rtc_audio, in_flight_packet_settles_once_on_close_or_write_error) {
    for (bool close : {false, true}) {
        detail::AudioBuffer buffer;
        const detail::AudioBuffer::Clock::time_point start{};
        buffer.begin(2, 1s);
        buffer.push(packet(1), start);
        buffer.push(packet(2), start);
        ASSERT_EQ(buffer.take(start), packet(1));
        if (close) {
            buffer.cancel();
            EXPECT_EQ(buffer.stats().pending, 1u);
            check_balance(buffer.stats());
        }
        buffer.complete(close);
        EXPECT_FALSE(buffer.stats().active);
        EXPECT_EQ(buffer.stats().pending, 0u);
        EXPECT_EQ(buffer.stats().discarded, close ? 1u : 2u);
        check_balance(buffer.stats());
    }
}

TEST(rtc_audio, validates_before_eviction_and_keeps_other_channels_live) {
    RtcPeer a("127.0.0.1"), b("127.0.0.1");
    EXPECT_THROW(a.pause_audio(2, 1s), std::logic_error);
    a.add_data_channel("events");
    a.add_send_track(RtcMedia::vp8_video, 103);
    connect(a, b);
    a.wait_track(RtcMedia::vp8_video, 3s);
    b.wait_track(RtcMedia::vp8_video, 3s);
    EXPECT_THROW(b.pause_audio(2, 1s), std::logic_error);
    EXPECT_THROW(a.pause_audio(0, 1s), std::invalid_argument);
    EXPECT_THROW(a.pause_audio(65, 1s), std::invalid_argument);
    EXPECT_THROW(a.pause_audio(2, 0ms), std::invalid_argument);
    EXPECT_THROW(a.pause_audio(2, -1ms), std::invalid_argument);
    EXPECT_THROW(a.resume_audio(), std::logic_error);
    a.pause_audio(2, 10s);
    EXPECT_THROW(a.pause_audio(1, 10s), std::logic_error);
    for (unsigned i = 1; i <= 3; ++i) {
        auto input = packet(i);
        a.send_rtp(audio, input);
        input[3] = std::byte{0}; // the buffer must own its copy
    }
    EXPECT_THROW(a.send_rtp(audio, packet(4, 199)), std::invalid_argument);
    EXPECT_THROW(a.send_rtp(audio, packet(4, 101, 97)), std::invalid_argument);
    auto oversized = packet(4);
    oversized.resize(65536);
    EXPECT_THROW(a.send_rtp(audio, oversized), std::length_error);
    a.send(std::string("live"));
    ASSERT_EQ(b.receive(3s), RtcMessage(std::string("live")));
    a.send_rtp(RtcMedia::vp8_video, packet(1, 103, 97));
    EXPECT_EQ(b.receive_rtp(RtcMedia::vp8_video, 3s), packet(1, 103, 97));
    EXPECT_THROW(b.receive_rtp(audio, 0ms), std::system_error);
    const auto held = a.stats();
    EXPECT_TRUE(held.audio_buffer.active);
    EXPECT_EQ(held.audio.sent, 0u);
    EXPECT_EQ(held.audio_buffer.pending, 2u);
    EXPECT_EQ(held.audio_buffer.accepted, 3u);
    EXPECT_EQ(held.audio_buffer.evicted, 1u);
    check_balance(held.audio_buffer);
    a.resume_audio();
    a.send_rtp(audio, packet(4));
    for (unsigned i = 2; i <= 4; ++i) EXPECT_EQ(b.receive_rtp(audio, 3s), packet(i));
    const auto after = a.stats();
    EXPECT_FALSE(after.audio_buffer.active);
    EXPECT_EQ(after.audio_buffer.sent, 2u);
    EXPECT_EQ(after.audio.sent, 3u);
    EXPECT_EQ(after.audio.sent_bytes, 3 * packet(1).size());
    check_balance(after.audio_buffer);
}

TEST(rtc_audio, cancel_and_reconnect_do_not_replay_or_advance_the_sequence) {
    RtcPeer a("127.0.0.1"), b("127.0.0.1");
    connect(a, b);
    a.pause_audio(64, 5s);
    a.send_rtp(audio, packet(1));
    a.cancel_audio_pause();
    a.cancel_audio_pause();
    a.send_rtp(audio, packet(2));
    EXPECT_EQ(b.receive_rtp(audio, 3s), packet(2));
    a.pause_audio(1, 5s);
    a.send_rtp(audio, packet(3));
    auto next = a.reconnect();
    auto remote = b.reconnect();
    const auto stats = a.stats();
    EXPECT_TRUE(stats.closed);
    EXPECT_FALSE(stats.audio_buffer.active);
    EXPECT_EQ(stats.audio_buffer.discarded, 2u);
    check_balance(stats.audio_buffer);
    EXPECT_THROW(a.resume_audio(), std::logic_error);
    next->apply_answer(remote->answer(next->offer(3s), 3s));
    next->wait_connected(3s);
    remote->wait_connected(3s);
    next->wait_track(audio, 3s);
    remote->wait_track(audio, 3s);
    EXPECT_EQ(next->stats().audio_buffer.accepted, 0u);
    next->pause_audio(1, 5s);
    auto input = packet(50);
    next->send_rtp(audio, input);
    next->resume_audio();
    input[3] = std::byte{3};
    EXPECT_EQ(remote->receive_rtp(audio, 3s), input);
}

TEST(rtc_audio, close_racing_resume_accounts_for_each_packet_once) {
    RtcPeer a("127.0.0.1"), b("127.0.0.1");
    connect(a, b);
    a.pause_audio(64, 10s);
    for (unsigned i = 0; i < 64; ++i) a.send_rtp(audio, packet(i));
    std::latch start(2);
    auto closing = std::async(std::launch::async, [&] {
        start.arrive_and_wait();
        a.close();
    });
    start.arrive_and_wait();
    try {
        a.resume_audio();
    } catch (const std::logic_error&) {
        // Close was observed before a send.
    } catch (const std::runtime_error&) {
        // The backend may reject a write already in flight.
    }
    closing.get();
    const auto result = a.stats();
    EXPECT_TRUE(result.closed);
    EXPECT_FALSE(result.audio_buffer.active);
    EXPECT_EQ(result.audio_buffer.pending, 0u);
    EXPECT_EQ(result.audio_buffer.sent, result.audio.sent);
    EXPECT_EQ(result.audio_buffer.sent + result.audio_buffer.discarded, 64u);
    check_balance(result.audio_buffer);
}

TEST(rtc_audio, ice_restart_flushes_both_directions_without_overtaking) {
    if (!RtcPeer::supports_ice_restart()) GTEST_SKIP();
    RtcPeer a("127.0.0.1"), b("127.0.0.1");
    b.add_send_track(audio, 102);
    connect(a, b);
    a.send_rtp(audio, packet(65534));
    ASSERT_EQ(b.receive_rtp(audio, 3s), packet(65534));
    a.pause_audio(8, 10s);
    b.pause_audio(8, 10s);
    const auto offer = a.restart_offer(3s, "127.0.0.2");
    a.send_rtp(audio, packet(65535));
    EXPECT_THROW(a.resume_audio(), std::logic_error);
    EXPECT_EQ(a.stats().audio_buffer.pending, 1u);
    const auto answer = b.answer_restart(offer, 3s);
    b.send_rtp(audio, packet(77, 102));
    a.send_rtp(audio, packet(65536));
    EXPECT_EQ(a.restart_offer(3s).generation, offer.generation);
    EXPECT_EQ(b.answer_restart(offer, 3s).generation, answer.generation);
    a.apply_restart_answer(answer);
    a.wait_connected(5s);
    b.wait_connected(5s);
    EXPECT_EQ(b.stats().audio.received, 1u);
    EXPECT_EQ(a.stats().audio.received, 0u);
    b.resume_audio();
    EXPECT_EQ(a.receive_rtp(audio, 3s), packet(77, 102));

    // Either side of the resume boundary is valid. The new packet must be last.
    std::latch start(2);
    auto producer = std::async(std::launch::async, [&] {
        start.arrive_and_wait();
        a.send_rtp(audio, packet(65537));
    });
    start.arrive_and_wait();
    a.resume_audio();
    producer.get();
    for (unsigned i = 65535; i <= 65537; ++i) EXPECT_EQ(b.receive_rtp(audio, 3s), packet(i));
    EXPECT_EQ(a.stats().audio.sent, 4u);
    EXPECT_EQ(b.stats().audio.received, 4u);
    EXPECT_EQ(b.stats().audio.queued, 0u);
    EXPECT_EQ(a.stats().audio_buffer.pending, 0u);
    check_balance(a.stats().audio_buffer);
    check_balance(b.stats().audio_buffer);
}
} // namespace
