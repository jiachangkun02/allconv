#include "transport/rtc.hpp"

#include <gtest/gtest.h>
#include <rtc/rtc.hpp>
#include "rtc_wait_observer.hpp"
#include "sdp_limits.hpp"
#include <array>
#include <chrono>
#include <future>
#include <stdexcept>
#include <thread>

namespace {
using namespace meili::transport;
using namespace std::chrono_literals;

void negotiate(RtcPeer& caller, RtcPeer& callee) {
    auto offer = caller.offer(5s);
    ASSERT_NE(offer.find(" typ host"), std::string::npos);
    ASSERT_NE(offer.find("a=fingerprint:"), std::string::npos);
    const auto answer = callee.answer(offer, 5s);
    caller.apply_answer(answer);
}

RtcBytes packet(unsigned pt, std::uint32_t ssrc) {
    return {std::byte{0x80}, std::byte(pt | 0x80), std::byte{0}, std::byte{1},
            std::byte{0}, std::byte{0}, std::byte{3}, std::byte{4},
            std::byte(ssrc >> 24), std::byte(ssrc >> 16), std::byte(ssrc >> 8), std::byte(ssrc),
            std::byte{0}, std::byte{0xf8}, std::byte{0xff}};
}

// The latch is signaled under the receive mutex just before the empty queue wait.
void expect_close_wakes_reader(RtcPeer& reader, RtcPeer& closer) {
    std::latch waiting(1);
    auto pending = std::async(std::launch::async, [&] {
        testing_detail::receive_waiting = &waiting;
        return reader.receive(6s);
    });
    waiting.wait();
    closer.close();
    ASSERT_EQ(pending.wait_for(1500ms), std::future_status::ready);
    EXPECT_EQ(pending.get(), std::nullopt);
}

// LiveKit PCTransport.isFullyEstablished waits for the negotiated data channels.
// Restarting at the SCTP connected event can interrupt the OPEN/ACK exchange.
TEST(rtc, connected_peer_can_use_the_negotiated_channel_immediately) {
    RtcPeer caller("127.0.0.1"), callee("127.0.0.1");
    caller.add_data_channel("events");
    negotiate(caller, callee);

    caller.wait_connected(3s);
    ASSERT_NO_THROW(caller.send(std::string("first")));
    callee.wait_connected(3s);
    ASSERT_NO_THROW(callee.send(std::string("reply")));
    EXPECT_EQ(callee.receive(3s), RtcMessage(std::string("first")));
    EXPECT_EQ(caller.receive(3s), RtcMessage(std::string("reply")));
}

TEST(rtc, reliable_channel_delivers_typed_messages_both_ways_and_closes) {
    RtcPeer caller("127.0.0.1"), callee("127.0.0.1");
    caller.add_data_channel("events");
    negotiate(caller, callee);
    caller.wait_data_channel(5s);
    callee.wait_data_channel(5s);
    // LiveKit TestBytesTrackStatsReportsEmptyMessages counts packets even at zero bytes.
    EXPECT_EQ(caller.stats().data.sent, 0u);
    for (const auto& msg : std::array<RtcMessage, 4>{std::string("voice"), RtcBytes{std::byte{0}, std::byte{255}}, std::string{}, RtcBytes{}}) {
        caller.send(msg);
        EXPECT_EQ(callee.receive(3s), msg);
        callee.send(msg);
        EXPECT_EQ(caller.receive(3s), msg);
    }
    const auto before = caller.stats();
    EXPECT_EQ(before.data.sent, 4u);
    EXPECT_EQ(before.data.received, 4u);
    EXPECT_EQ(before.data.sent_bytes, 7u);
    EXPECT_EQ(before.data.received_bytes, 7u);
    EXPECT_EQ(before.data.queued, 0u);
    EXPECT_GT(before.ice_changes, 0u);
    EXPECT_THROW(caller.send(RtcBytes(65537)), std::length_error);
    caller.send(std::string("still open"));
    EXPECT_EQ(callee.receive(3s), RtcMessage(std::string("still open")));
    expect_close_wakes_reader(callee, caller);
    EXPECT_THROW(caller.send(std::string("late")), std::exception);
    caller.close();
    EXPECT_TRUE(caller.stats().closed);
    EXPECT_EQ(caller.stats().ice, RtcIceState::closed);
    EXPECT_EQ(caller.stats().data.sent, 5u);
}

template<class Predicate> bool eventually(Predicate ready) {
    auto deadline = std::chrono::steady_clock::now() + 3s;
    while (!ready()) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(2ms);
    }
    return true;
}

// LiveKit TestDataChannelBufferLimitFailsConnection: the receiver must see an
// explicit failure, not a successful read with a missing reliable message.
TEST(rtc, reliable_queue_overflow_reports_the_first_failure) {
    RtcPeer a("127.0.0.1"), b("127.0.0.1");
    a.add_data_channel("events");
    a.add_send_track(RtcMedia::opus_audio, 101);
    b.add_send_track(RtcMedia::opus_audio, 102);
    EXPECT_THROW(a.send(std::string("early")), std::logic_error);
    negotiate(a, b);
    a.wait_data_channel(3s);
    b.wait_data_channel(3s);
    b.wait_connected(3s);
    b.wait_track(RtcMedia::opus_audio, 3s);
    b.pause_audio(1, 10s);
    b.send_rtp(RtcMedia::opus_audio, packet(111, 102));
    ASSERT_EQ(b.stats().audio_buffer.pending, 1u);
    for (int n = 0; n < 64; ++n) a.send(std::to_string(n));
    ASSERT_TRUE(eventually([&] { return b.stats().data.queued == 64; }));
    EXPECT_EQ(b.stats().failure, RtcFailure::none);
    a.send(std::string("one too many"));
    ASSERT_TRUE(eventually([&] { return b.stats().failure == RtcFailure::reliable_overflow; }));
    EXPECT_FALSE(b.stats().connected);
    EXPECT_THROW(b.receive(0ms), std::runtime_error);
    EXPECT_THROW(b.resume_audio(), std::runtime_error);
    EXPECT_FALSE(b.stats().audio_buffer.active);
    EXPECT_EQ(b.stats().audio_buffer.discarded, 1u);
    EXPECT_EQ(b.stats().audio_buffer.pending, 0u);
    b.close();
    EXPECT_EQ(b.stats().failure, RtcFailure::reliable_overflow);
    EXPECT_EQ(b.stats().data.received, 64u);
}

TEST(rtc, data_send_budget_rejects_overflow_and_allows_retry) {
    RtcConfig config;
    config.send_buffer_bytes = 4;
    RtcPeer a("127.0.0.1", config), b("127.0.0.1");
    a.add_data_channel("events");
    negotiate(a, b);
    a.wait_data_channel(3s);
    b.wait_data_channel(3s);
    EXPECT_THROW(a.send(std::string("12345")), std::system_error);
    a.send(std::string("1234"));
    EXPECT_EQ(b.receive(3s), RtcMessage(std::string("1234")));
    EXPECT_EQ(a.stats().send_backpressure, 1u);
    EXPECT_EQ(a.stats().data.sent, 1u);
}

TEST(rtc, rejects_incomplete_ice_configuration) {
    RtcConfig config;
    config.relay_only = true;
    EXPECT_THROW(RtcPeer("127.0.0.1", config), std::invalid_argument);
    config.turn.push_back({"localhost", 3478, "user", ""});
    EXPECT_THROW(RtcPeer("127.0.0.1", config), std::invalid_argument);
    config.turn.clear();
    config.relay_only = false;
    config.stun = RtcStunServer{"", 3478};
    EXPECT_THROW(RtcPeer("127.0.0.1", config), std::invalid_argument);
    for (auto host : {"[::1", "[::1]:3478", "[localhost]", "[[::1]]"}) {
        config.stun->host = host;
        EXPECT_THROW(RtcPeer("127.0.0.1", config), std::invalid_argument) << host;
    }
}

TEST(rtc, enabling_active_ice_tcp_keeps_udp_for_two_active_peers) {
    RtcConfig config;
    config.enable_ice_tcp = true;
    RtcPeer a("127.0.0.1", config), b("127.0.0.1", config);
    a.add_data_channel("events");
    auto offer = a.offer(3s);
    ASSERT_NE(offer.find("tcptype active"), std::string::npos);
    a.apply_answer(b.answer(offer, 3s));
    a.wait_connected(3s);
    a.wait_data_channel(3s);
    b.wait_data_channel(3s);
    a.send(std::string("udp"));
    ASSERT_EQ(b.receive(3s), RtcMessage(std::string("udp")));
    ASSERT_TRUE(a.stats().path_known);
    EXPECT_FALSE(a.stats().tcp);
}

TEST(rtc, slow_audio_reader_keeps_the_newest_packets) {
    RtcPeer a("127.0.0.1"), b("127.0.0.1");
    constexpr auto kind = RtcMedia::opus_audio;
    a.add_send_track(kind, 101);
    negotiate(a, b);
    a.wait_track(kind, 3s);
    b.wait_track(kind, 3s);
    auto audio = packet(111, 101);
    // Establish arrival order independently of UDP reordering. Leave every
    // packet in the receive queue until the first one has been evicted.
    for (std::uint64_t seq = 1; seq <= 65; ++seq) {
        audio[3] = std::byte(seq);
        a.send_rtp(kind, audio);
        ASSERT_TRUE(eventually([&] { return b.stats().audio.received == seq; })) << seq;
    }
    auto stats = b.stats();
    EXPECT_EQ(stats.audio.queued, 64u);
    EXPECT_EQ(stats.audio.dropped, 1u);
    EXPECT_EQ(stats.audio.received_bytes, 65 * audio.size());
    EXPECT_EQ(a.stats().audio.sent, 65u);
    EXPECT_EQ(stats.video.received, 0u);
    for (int seq = 2; seq <= 65; ++seq) {
        audio[3] = std::byte(seq);
        ASSERT_EQ(b.receive_rtp(kind, 1s), audio);
    }
    EXPECT_EQ(b.stats().audio.queued, 0u);
}

TEST(rtc, audio_in_both_directions_and_video_share_the_connection) {
    RtcPeer caller("127.0.0.1"), callee("127.0.0.1");
    caller.add_send_track(RtcMedia::opus_audio, 101);
    callee.add_send_track(RtcMedia::opus_audio, 202);
    caller.add_send_track(RtcMedia::h264_video, 303);
    caller.add_data_channel("events");
    negotiate(caller, callee);
    caller.wait_data_channel(5s);
    for (auto kind : {RtcMedia::opus_audio, RtcMedia::h264_video}) {
        caller.wait_track(kind, 5s);
        callee.wait_track(kind, 5s);
    }
    auto audio = packet(111, 101);
    auto reply = packet(111, 202);
    auto video = packet(96, 303);
    caller.send_rtp(RtcMedia::opus_audio, audio);
    callee.send_rtp(RtcMedia::opus_audio, reply);
    caller.send_rtp(RtcMedia::h264_video, video);
    EXPECT_EQ(callee.receive_rtp(RtcMedia::opus_audio, 3s), audio);
    EXPECT_EQ(caller.receive_rtp(RtcMedia::opus_audio, 3s), reply);
    EXPECT_EQ(callee.receive_rtp(RtcMedia::h264_video, 3s), video);
    EXPECT_THROW(callee.send_rtp(RtcMedia::h264_video, video), std::logic_error);
}

TEST(rtc, vp8_validates_rtp_before_a_valid_packet_is_delivered) {
    RtcPeer a("127.0.0.1"), b("127.0.0.1");
    a.add_send_track(RtcMedia::vp8_video, 401);
    negotiate(a, b);
    a.wait_track(RtcMedia::vp8_video, 5s);
    b.wait_track(RtcMedia::vp8_video, 5s);
    auto valid = packet(a.payload_type(RtcMedia::vp8_video), 401);
    auto wrong_pt = packet(111, 401);
    EXPECT_THROW(a.send_rtp(RtcMedia::vp8_video, wrong_pt), std::invalid_argument);
    EXPECT_THROW(a.send_rtp(RtcMedia::vp8_video, packet(97, 402)), std::invalid_argument);
    auto short_extension = valid;
    short_extension[0] |= std::byte{0x10};
    EXPECT_THROW(a.send_rtp(RtcMedia::vp8_video, short_extension), std::invalid_argument);
    a.send_rtp(RtcMedia::vp8_video, valid);
    EXPECT_EQ(b.receive_rtp(RtcMedia::vp8_video, 3s), valid);
}

// livekit/livekit@8a74bad pkg/rtc/transport_media_sections_test.go
// TestRemoteDescriptionResourceLimits: vary one dimension at a time.
TEST(rtc, remote_description_resource_limits) {
    auto boundary = [](std::string sdp, const std::string& field, int limit) {
        for (int i = 0; i < limit; ++i) sdp += field;
        EXPECT_NO_THROW(detail::check_remote_sdp(sdp));
        EXPECT_THROW(detail::check_remote_sdp(sdp + field), std::length_error);
    };
    boundary("", "m=video 0 RTP/AVP 96\r\n", 16);
    boundary("m=audio 9 RTP/AVP", "  111", 128);
    boundary("", "a=x\n", 256);
    boundary("a=x\nm=audio 9 RTP/AVP 111\n", "a=x\n", 256);
    boundary("a=candidate:1 1 udp 1 192.0.2.1 5000 typ host\nm=audio 9 RTP/AVP 111\n",
             "a=candidate:2 1 udp 1 192.0.2.1 5001 typ host\n", 19);
    EXPECT_NO_THROW(detail::check_remote_sdp(std::string(128 * 1024, '\n')));
    EXPECT_THROW(detail::check_remote_sdp(std::string("v=0\0", 4)), std::invalid_argument);
    // Formatted integer extraction would otherwise accept several PTs as one field.
    EXPECT_THROW(detail::check_remote_sdp("m=audio 9 RTP/AVP 111+96+97\n"), std::invalid_argument);
    EXPECT_THROW(detail::check_remote_sdp("m=audio 9RTP/AVP 111\n"), std::invalid_argument);
    const std::string data = "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\na=mid:events\n";
    EXPECT_THROW(detail::check_remote_sdp(data + data), std::invalid_argument);
}

TEST(rtc, oversize_sdp_is_rejected_before_negotiation_changes) {
    RtcPeer a("127.0.0.1"), b("127.0.0.1");
    a.add_data_channel("events");
    const auto offer = a.offer(3s);
    const std::string padding(128 * 1024, '\n');
    ASSERT_THROW(b.answer(offer + padding, 3s), std::length_error);
    const auto answer = b.answer(offer, 3s);
    ASSERT_THROW(a.apply_answer(answer + padding), std::length_error);
    EXPECT_EQ(a.stats().sdp_rejections, 1u);
    EXPECT_EQ(b.stats().sdp_rejections, 1u);
    a.apply_answer(answer);
    a.wait_data_channel(3s);
    a.send(std::string("ok"));
    EXPECT_EQ(b.receive(3s), RtcMessage(std::string("ok")));
}

// livekit/livekit@8a74bad pkg/rtc/transport_test.go TestMissingAnswerDuringICERestart.
TEST(rtc, ice_restart_retries_lost_signaling_and_rejects_stale_answers) {
    RtcPeer a("127.0.0.1"), b("127.0.0.1");
    a.add_data_channel("events");
    const auto offer = a.offer(3s);
    const auto answer = b.answer(offer, 3s);
    a.apply_answer(answer);
    a.wait_data_channel(3s);
    b.wait_data_channel(3s);
    a.send(std::string("before"));
    ASSERT_EQ(b.receive(3s), RtcMessage(std::string("before")));
    a.wait_connected(3s);
    b.wait_connected(3s);
    if (!RtcPeer::supports_ice_restart()) {
        EXPECT_THROW(a.restart_offer(3s), std::system_error);
        return;
    }
    const auto next = a.restart_offer(3s);
    EXPECT_THROW(a.wait_connected(0ms), std::system_error);
    EXPECT_THROW(a.wait_data_channel(0ms), std::system_error);
    EXPECT_THROW(a.send(std::string("pending")), std::logic_error);
    EXPECT_THROW(b.answer_restart({next.generation + 1, next.sdp}, 3s), std::invalid_argument);
    const auto reply = b.answer_restart(next, 3s);
    auto check_restart = [](const std::string& before, const std::string& after) {
        rtc::Description old(before), now(after);
        EXPECT_TRUE(old.iceUfrag() != now.iceUfrag() && old.icePwd() != now.icePwd());
        ASSERT_TRUE(old.fingerprint() && now.fingerprint());
        EXPECT_EQ(old.fingerprint()->value, now.fingerprint()->value);
    };
    check_restart(offer, next.sdp);
    check_restart(answer, reply.sdp);
    EXPECT_TRUE(a.restart_offer(3s).sdp == next.sdp);
    EXPECT_TRUE(b.answer_restart(next, 3s).sdp == reply.sdp);
    EXPECT_THROW(a.apply_restart_answer({reply.generation, answer}), std::invalid_argument);
    a.apply_restart_answer(reply);
    a.wait_connected(5s);
    b.wait_connected(5s);
    b.send(std::string("after"));
    EXPECT_EQ(a.receive(3s), RtcMessage(std::string("after")));
    const auto second = a.restart_offer(3s);
    EXPECT_THROW(a.apply_restart_answer(reply), std::invalid_argument);
    a.apply_restart_answer(b.answer_restart(second, 3s));
    a.wait_connected(5s);
    b.wait_connected(5s);
    a.send(std::string("back"));
    EXPECT_EQ(b.receive(3s), RtcMessage(std::string("back")));
    a.close();
    EXPECT_THROW(a.restart_offer(3s), std::logic_error);
}

// LiveKit #5338. The budget applies to the new SDP, independent of the old description.
TEST(rtc, ice_restart_at_sdp_limit_preserves_media_across_address_change) {
    if (!RtcPeer::supports_ice_restart()) GTEST_SKIP();
    RtcPeer a("127.0.0.1"), b("127.0.0.1");
    constexpr auto audio = RtcMedia::opus_audio;
    a.add_data_channel("events");
    a.add_send_track(audio, 101);
    negotiate(a, b);
    a.wait_data_channel(3s);
    b.wait_data_channel(3s);
    a.wait_track(audio, 3s);
    b.wait_track(audio, 3s);
    auto frame = packet(111, 101);
    a.send_rtp(audio, frame);
    ASSERT_EQ(b.receive_rtp(audio, 3s), frame);
    a.wait_connected(3s);
    b.wait_connected(3s);
    auto next = a.restart_offer(3s, "127.0.0.2");
    EXPECT_THROW(a.send_rtp(audio, frame), std::logic_error);
    EXPECT_EQ(a.stats().audio_buffer.accepted, 0u);
    ASSERT_NE(next.sdp.find("127.0.0.2"), std::string::npos);
    // A valid session-level extension fills the remaining byte budget.
    const auto pos = next.sdp.find("m=");
    ASSERT_NE(pos, std::string::npos);
    next.sdp.insert(pos, "a=x:" + std::string(128 * 1024 - next.sdp.size() - 6, 'x') + "\r\n");
    ASSERT_EQ(next.sdp.size(), 128 * 1024u);
    EXPECT_THROW(b.answer_restart({next.generation, next.sdp + "\n"}, 3s), std::length_error);
    EXPECT_TRUE(b.stats().connected);
    a.apply_restart_answer(b.answer_restart(next, 3s));
    a.wait_connected(5s);
    b.wait_connected(5s);
    frame[3] = std::byte{2};
    a.send_rtp(audio, frame);
    EXPECT_EQ(b.receive_rtp(audio, 3s), frame);
    EXPECT_EQ(b.stats().audio.received, 2u);
    b.send(std::string("after"));
    EXPECT_EQ(a.receive(3s), RtcMessage(std::string("after")));
}

// LiveKit TestMediaTrackSubscriptionsResumeSeedsDownTrack: closing a pending
// replacement must not throw away the last sequence sent on the reused SSRC.
TEST(rtc, full_reconnect_preserves_sequence_through_an_unbound_replacement) {
    constexpr auto audio = RtcMedia::opus_audio;
    RtcPeer a("127.0.0.1"), b("127.0.0.1");
    a.add_data_channel("events");
    a.add_send_track(audio, 101);
    negotiate(a, b);
    a.wait_track(audio, 3s);
    b.wait_track(audio, 3s);
    auto last = packet(111, 101);
    last[2] = last[3] = std::byte{255};
    a.send_rtp(audio, last);
    ASSERT_EQ(b.receive_rtp(audio, 3s), last);
    a.close();
    auto pending = a.reconnect();
    auto caller = pending->reconnect();
    auto callee = b.reconnect();
    ASSERT_TRUE(pending->stats().closed);
    negotiate(*caller, *callee);
    caller->wait_data_channel(3s);
    callee->wait_data_channel(3s);
    caller->wait_track(audio, 3s);
    callee->wait_track(audio, 3s);
    for (int i = 0; i < 3; ++i) {
        auto input = packet(111, 101);
        input[3] = std::byte(90 + i);
        input[7] = std::byte(10 + i);
        caller->send_rtp(audio, input);
        auto expected = input;
        expected[3] = std::byte(i);
        EXPECT_EQ(callee->receive_rtp(audio, 3s), expected);
    }
    caller->send(std::string("resumed"));
    EXPECT_EQ(callee->receive(3s), RtcMessage(std::string("resumed")));
}

TEST(rtc, answer_must_match_offered_media_sections) {
    RtcPeer a("127.0.0.1"), b("127.0.0.1");
    a.add_send_track(RtcMedia::opus_audio, 123);
    auto valid = b.answer(a.offer(3s), 3s);
    auto mismatched = valid;
    const auto mid = mismatched.find("a=mid:audio");
    ASSERT_NE(mid, std::string::npos);
    mismatched.replace(mid, 11, "a=mid:other");
    EXPECT_THROW(a.apply_answer(mismatched), std::invalid_argument);
    a.apply_answer(valid);
    a.wait_track(RtcMedia::opus_audio, 3s);
}

TEST(rtc, duplicate_mid_is_rejected_before_attaching_tracks) {
    RtcPeer a("127.0.0.1"), b("127.0.0.1");
    a.add_send_track(RtcMedia::opus_audio, 101);
    a.add_send_track(RtcMedia::vp8_video, 102);
    const auto offer = a.offer(3s);
    auto duplicate = offer;
    const auto pos = duplicate.find("a=mid:video");
    ASSERT_NE(pos, std::string::npos);
    duplicate.replace(pos, 11, "a=mid:audio");
    ASSERT_THROW(b.answer(duplicate, 3s), std::invalid_argument);
    EXPECT_EQ(b.stats().sdp_rejections, 1u);
    a.apply_answer(b.answer(offer, 3s));
    a.wait_track(RtcMedia::opus_audio, 3s);
}

TEST(rtc, local_close_wakes_waiter_and_unconnected_calls_have_deadlines) {
    RtcPeer p("127.0.0.1");
    EXPECT_THROW(p.wait_data_channel(1ms), std::system_error);
    EXPECT_THROW(p.add_send_track(RtcMedia::opus_audio, 0), std::invalid_argument);
    expect_close_wakes_reader(p, p);
    EXPECT_THROW(p.offer(1s), std::logic_error);
}
} // namespace
