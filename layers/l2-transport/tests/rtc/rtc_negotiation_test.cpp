#include "transport/rtc.hpp"

#include <gtest/gtest.h>
#include <rtc/rtc.hpp>
#include <chrono>
#include <future>
#include <latch>
#include <string_view>

namespace {
using namespace std::chrono_literals;
using namespace meili::transport;
constexpr auto mid_uri = "urn:ietf:params:rtp-hdrext:sdes:mid";

RtcBytes rtp(int pt, std::uint16_t seq, std::uint32_t source, std::string_view mid = {}, bool two_byte = false) {
    RtcBytes data{std::byte{0x80}, std::byte(pt), std::byte(seq >> 8), std::byte(seq),
                  std::byte{0}, std::byte{0}, std::byte{0}, std::byte(seq),
                  std::byte(source >> 24), std::byte(source >> 16), std::byte(source >> 8), std::byte(source)};
    if (!mid.empty()) {
        data[0] = std::byte{0x90};
        data.insert(data.end(), {two_byte ? std::byte{0x10} : std::byte{0xbe},
                                 two_byte ? std::byte{0} : std::byte{0xde}, std::byte{0}, std::byte{0}});
        if (two_byte) {
            data.push_back(std::byte{1});
            data.push_back(std::byte(mid.size()));
        } else {
            data.push_back(std::byte(0x10 | (mid.size() - 1)));
        }
        for (char c : mid) data.push_back(std::byte(c));
        while (data.size() % 4) data.push_back(std::byte{0});
        data[15] = std::byte((data.size() - 16) / 4);
    }
    data.push_back(std::byte{0x3f});
    return data;
}

// A native peer keeps its SSRCs out of SDP. The SSRC first appears on the wire.
void check_bundle(bool native_offers, std::string previous_video_codec = {}) {
    std::promise<void> gathered, audio_ready, video_ready;
    rtc::Configuration cfg;
    cfg.bindAddress = "127.0.0.1";
    cfg.disableAutoNegotiation = true;
    rtc::PeerConnection native(cfg);
    native.onGatheringStateChange([&](auto state) {
        if (state == rtc::PeerConnection::GatheringState::Complete) gathered.set_value();
    });
    rtc::Description::Audio audio("audio", rtc::Description::Direction::SendOnly);
    rtc::Description::Video video("video", rtc::Description::Direction::SendOnly);
    const int apt = native_offers ? 109 : 111;
    const int vpt = native_offers ? 110 : 97;
    audio.addOpusCodec(apt);
    video.addVP8Codec(vpt);
    audio.addExtMap({1, mid_uri});
    video.addExtMap({1, mid_uri});
    std::shared_ptr<rtc::Track> stopped_track;
    if (!previous_video_codec.empty()) {
        rtc::Description::Video previous("previous-video", rtc::Description::Direction::Inactive);
        previous.addVideoCodec(98, previous_video_codec);
        stopped_track = native.addTrack(std::move(previous));
    }
    auto at = native.addTrack(std::move(audio));
    auto vt = native.addTrack(std::move(video));
    at->onOpen([&] { audio_ready.set_value(); });
    vt->onOpen([&] { video_ready.set_value(); });

    RtcPeer dest("127.0.0.1");
    if (!native_offers) {
        dest.add_send_track(RtcMedia::opus_audio, 300);
        dest.add_send_track(RtcMedia::vp8_video, 400);
        native.setRemoteDescription(rtc::Description(dest.offer(5s), rtc::Description::Type::Offer));
    }
    native.setLocalDescription(native_offers ? rtc::Description::Type::Offer : rtc::Description::Type::Answer);
    ASSERT_EQ(gathered.get_future().wait_for(5s), std::future_status::ready);
    const std::string remote(*native.localDescription());
    ASSERT_EQ(remote.find("a=ssrc:"), std::string::npos);
    if (native_offers) {
        auto answer = dest.answer(remote, 5s);
        ASSERT_NE(answer.find(mid_uri), std::string::npos);
        native.setRemoteDescription(rtc::Description(answer, rtc::Description::Type::Answer));
    } else {
        dest.apply_answer(remote);
    }
    ASSERT_EQ(audio_ready.get_future().wait_for(5s), std::future_status::ready);
    ASSERT_EQ(video_ready.get_future().wait_for(5s), std::future_status::ready);
    dest.wait_track(RtcMedia::opus_audio, 5s);
    dest.wait_track(RtcMedia::vp8_video, 5s);

    // Interleave sources, then omit MID after initial association. Use both
    // RFC 8285 element encodings. Packet bytes must survive the hand-off.
    EXPECT_EQ(dest.payload_type(RtcMedia::opus_audio), apt);
    EXPECT_EQ(dest.payload_type(RtcMedia::vp8_video), vpt);
    // An explicit MID naming the wrong track cannot be rescued by a unique PT.
    at->send(rtp(apt, 0, 222, "video"));
    for (std::uint16_t seq : {1, 2}) {
        auto a = rtp(apt, seq, 222, seq == 1 ? "audio" : "");
        auto v = rtp(vpt, seq, 333, seq == 1 ? "video" : "", true);
        vt->send(v);
        at->send(a);
        ASSERT_EQ(dest.receive_rtp(RtcMedia::opus_audio, 2s), a);
        ASSERT_EQ(dest.receive_rtp(RtcMedia::vp8_video, 2s), v);
    }
}
TEST(rtc, bundled_mid_routes_unannounced_sources_from_an_offerer) { check_bundle(true); }
TEST(rtc, bundled_mid_routes_unannounced_sources_from_an_answerer) { check_bundle(false); }
TEST(rtc, inactive_video_does_not_end_another_video_section) {
    check_bundle(true, "AV1");
    check_bundle(true, "VP8");
}

// Keep SCTP up without sending a DataChannel OPEN. This makes the gap between
// transport connectivity and LiveKit's fully-established state reproducible.
TEST(rtc, incoming_channel_must_open_before_the_peer_is_ready) {
    std::promise<void> gathered, associated;
    rtc::Configuration cfg;
    cfg.bindAddress = "127.0.0.1";
    cfg.disableAutoNegotiation = true;
    rtc::PeerConnection native(cfg);
    native.onGatheringStateChange([&](auto state) {
        if (state == rtc::PeerConnection::GatheringState::Complete) gathered.set_value();
    });
    rtc::DataChannelInit reserved;
    reserved.negotiated = true;
    reserved.id = 3;
    auto stream = native.createDataChannel("out-of-band", reserved);
    stream->onOpen([&] { associated.set_value(); });
    native.setLocalDescription(rtc::Description::Type::Offer);
    ASSERT_EQ(gathered.get_future().wait_for(5s), std::future_status::ready);
    RtcPeer peer("127.0.0.1");
    const auto answer = peer.answer(std::string(*native.localDescription()), 5s);
    native.setRemoteDescription(rtc::Description(answer, rtc::Description::Type::Answer));
    ASSERT_EQ(associated.get_future().wait_for(5s), std::future_status::ready);
    EXPECT_THROW(peer.wait_connected(100ms), std::system_error);
    EXPECT_FALSE(peer.stats().connected);

    auto channel = native.createDataChannel("events");
    peer.wait_connected(3s);
    EXPECT_TRUE(peer.stats().connected);
    channel->send(std::string("ready"));
    EXPECT_EQ(peer.receive(3s), RtcMessage(std::string("ready")));
}

enum class VideoSection { inactive, rejected, inactive_av1 };

void check_disabled_video(VideoSection mode, bool disable_in_offer = false) {
    RtcPeer a("127.0.0.1"), b("127.0.0.1");
    a.add_data_channel("events");
    a.add_send_track(RtcMedia::opus_audio, 210);
    a.add_send_track(RtcMedia::vp8_video, 211);
    auto disable = [mode](rtc::Description& description) {
      for (int i = 0; i < description.mediaCount(); ++i) {
        auto entry = description.media(i);
        auto* media = std::get_if<rtc::Description::Media*>(&entry);
        if (media && (*media)->type() == "video") {
            (*media)->setDirection(rtc::Description::Direction::Inactive);
            if (mode == VideoSection::rejected) (*media)->markRemoved();
            if (mode == VideoSection::inactive_av1) (*media)->rtpMap(97)->format = "AV1";
        }
      }
    };
    auto offer = rtc::Description(a.offer(5s), rtc::Description::Type::Offer);
    if (disable_in_offer) disable(offer);
    auto answer = rtc::Description(b.answer(std::string(offer), 5s), rtc::Description::Type::Answer);
    if (!disable_in_offer) disable(answer);
    a.apply_answer(std::string(answer));
    // Restart as soon as the connection is ready, without a separate channel wait.
    if (disable_in_offer && mode == VideoSection::rejected && RtcPeer::supports_ice_restart()) {
        a.wait_connected(5s);
        b.wait_connected(5s);
        auto restart = a.restart_offer(5s);
        rtc::Description updated(restart.sdp, rtc::Description::Type::Offer);
        disable(updated);
        restart.sdp = std::string(updated);
        a.apply_restart_answer(b.answer_restart(restart, 5s));
        a.wait_connected(5s);
        b.wait_connected(5s);
    }
    a.wait_track(RtcMedia::opus_audio, 5s);
    b.wait_track(RtcMedia::opus_audio, 5s);
    auto packet = rtp(111, 1, 210);
    a.send_rtp(RtcMedia::opus_audio, packet);
    EXPECT_EQ(b.receive_rtp(RtcMedia::opus_audio, 2s), packet);
    a.wait_data_channel(5s);
    b.wait_data_channel(5s);
    a.send(std::string("audio only"));
    EXPECT_EQ(b.receive(2s), RtcMessage(std::string("audio only")));
    EXPECT_THROW(a.wait_track(RtcMedia::vp8_video, 100ms), std::logic_error);
    EXPECT_THROW(a.send_rtp(RtcMedia::vp8_video, rtp(97, 1, 211)), std::logic_error);
    EXPECT_EQ(a.receive_rtp(RtcMedia::vp8_video, 0ms), std::nullopt);
    if (disable_in_offer) {
        EXPECT_THROW(b.wait_track(RtcMedia::vp8_video, 100ms), std::logic_error);
        EXPECT_EQ(b.receive_rtp(RtcMedia::vp8_video, 0ms), std::nullopt);
    }
}
TEST(rtc, inactive_video_answer_preserves_audio_and_data) { check_disabled_video(VideoSection::inactive); }
TEST(rtc, rejected_video_answer_preserves_audio_and_data) { check_disabled_video(VideoSection::rejected); }
TEST(rtc, inactive_video_offer_preserves_audio_and_data) { check_disabled_video(VideoSection::inactive, true); }
TEST(rtc, disabled_video_offer_preserves_audio_and_data) { check_disabled_video(VideoSection::rejected, true); }
TEST(rtc, inactive_unconfigured_codec_preserves_audio_and_data) {
    check_disabled_video(VideoSection::inactive_av1, true);
}

// LiveKit TestICERestartOfferWithRejectedSection. A stopped transceiver
// keeps its MID outside BUNDLE and may have different ICE credentials.
void check_restart_with_rejected_section(RtcMedia stopped) {
    if (!RtcPeer::supports_ice_restart()) GTEST_SKIP();
    constexpr auto audio = RtcMedia::opus_audio, video = RtcMedia::vp8_video;
    const auto kept = stopped == audio ? video : audio;
    RtcPeer caller("127.0.0.1"), callee("127.0.0.1");
    caller.add_data_channel("events");
    caller.add_send_track(audio, 210);
    caller.add_send_track(video, 211);
    caller.apply_answer(callee.answer(caller.offer(5s), 5s));
    caller.wait_connected(5s);
    callee.wait_connected(5s);
    for (auto kind : {audio, video}) {
        caller.wait_track(kind, 5s);
        callee.wait_track(kind, 5s);
    }
    const auto before = rtp(caller.payload_type(stopped), 1, stopped == audio ? 210 : 211);
    caller.send_rtp(stopped, before);
    ASSERT_EQ(callee.receive_rtp(stopped, 2s), before);

    if (stopped == audio) {
        caller.pause_audio(2, 5s);
        caller.send_rtp(audio, rtp(111, 2, 210));
    }
    auto offer = caller.restart_offer(5s);
    rtc::Description desc(offer.sdp, rtc::Description::Type::Offer);
    auto* rejected = std::get<rtc::Description::Media*>(desc.media(stopped == audio ? 0 : 1));
    ASSERT_EQ(rejected->type(), stopped == audio ? "audio" : "video");
    rejected->markRemoved();
    rejected->setDirection(rtc::Description::Direction::Inactive);
    offer.sdp = std::string(desc);
    const auto line = "m=" + rejected->type() + " 0 ";
    const auto start = offer.sdp.find(line);
    ASSERT_NE(start, std::string::npos);
    for (auto key : {"a=ice-ufrag:", "a=ice-pwd:"}) {
        const auto pos = offer.sdp.find(key, start);
        ASSERT_LT(pos, offer.sdp.find("\r\nm=", start));
        offer.sdp.insert(pos + std::string_view(key).size(), "rejected");
    }
    const auto answer = callee.answer_restart(offer, 5s);
    EXPECT_NE(answer.sdp.find(line), std::string::npos);
    caller.apply_restart_answer(answer);
    if (stopped == audio) {
        EXPECT_FALSE(caller.stats().audio_buffer.active);
        EXPECT_EQ(caller.stats().audio_buffer.pending, 0u);
    }
    caller.wait_connected(5s);
    callee.wait_connected(5s);

    if (stopped == audio) {
        EXPECT_THROW(caller.resume_audio(), std::logic_error);
        EXPECT_EQ(caller.stats().audio_buffer.discarded, 1u);
    }
    EXPECT_THROW(caller.send_rtp(stopped, before), std::logic_error);
    EXPECT_EQ(callee.receive_rtp(stopped, 0ms), std::nullopt);
    const auto after = rtp(caller.payload_type(kept), 2, kept == audio ? 210 : 211);
    caller.send_rtp(kept, after);
    EXPECT_EQ(callee.receive_rtp(kept, 2s), after);
    callee.send(std::string("still connected"));
    EXPECT_EQ(caller.receive(2s), RtcMessage(std::string("still connected")));
}

TEST(rtc, ice_restart_keeps_audio_and_data_when_video_is_rejected) {
    check_restart_with_rejected_section(RtcMedia::vp8_video);
}

TEST(rtc, ice_restart_uses_the_first_surviving_bundle_section) {
    check_restart_with_rejected_section(RtcMedia::opus_audio);
}

TEST(rtc, answer_can_omit_the_optional_mid_extension) {
    RtcPeer caller("127.0.0.1"), callee("127.0.0.1");
    caller.add_send_track(RtcMedia::opus_audio, 123);
    callee.add_send_track(RtcMedia::opus_audio, 456);
    auto answer = rtc::Description(callee.answer(caller.offer(5s), 5s), rtc::Description::Type::Answer);
    auto* media = std::get<rtc::Description::Media*>(answer.media(0));
    media->removeExtMap(1);
    caller.apply_answer(std::string(answer));
    caller.wait_track(RtcMedia::opus_audio, 5s);
    callee.wait_track(RtcMedia::opus_audio, 5s);
    auto packet = rtp(111, 1, 456);
    callee.send_rtp(RtcMedia::opus_audio, packet);
    EXPECT_EQ(caller.receive_rtp(RtcMedia::opus_audio, 2s), packet);
}

// Keep the original channel usable across each negotiation and assert real
// delivery on the new track (LiveKit test/scenarios.go, not just SDP shape).
TEST(rtc, renegotiation_adds_tracks_without_resetting_the_connection) {
    RtcPeer a("127.0.0.1"), b("127.0.0.1");
    a.add_data_channel("events");
    const auto initial = a.offer(3s);
    a.apply_answer(b.answer(initial, 3s));
    a.wait_connected(3s);
    b.wait_connected(3s);
    for (auto kind : {RtcMedia::opus_audio, RtcMedia::vp8_video}) {
        const auto ssrc = kind == RtcMedia::opus_audio ? 10u : 20u;
        a.add_send_track(kind, ssrc);
        auto offer = a.offer(3s);
        EXPECT_TRUE(rtc::Description(offer).iceUfrag() == rtc::Description(initial).iceUfrag());
        // LiveKit TestSignalStateCheckTimerDataRace starts both operations at
        // the same gate. Our path stats read the MID being updated by SDP.
        std::latch start(2);
        auto reader = std::async(std::launch::async, [&] {
            start.arrive_and_wait();
            for (int i = 0; i < 200; ++i)
                if (!a.stats().connected || !b.stats().connected) return false;
            return true;
        });
        start.arrive_and_wait();
        a.apply_answer(b.answer(offer, 3s));
        EXPECT_TRUE(reader.get());
        a.wait_track(kind, 3s);
        b.wait_track(kind, 3s);
        const auto media = rtp(a.payload_type(kind), 1, ssrc);
        a.send_rtp(kind, media);
        EXPECT_EQ(b.receive_rtp(kind, 2s), media);
        b.send(std::string("still here"));
        EXPECT_EQ(a.receive(2s), RtcMessage(std::string("still here")));
    }
    auto audio = rtp(111, 2, 10);
    a.send_rtp(RtcMedia::opus_audio, audio);
    EXPECT_EQ(b.receive_rtp(RtcMedia::opus_audio, 2s), audio);
}
} // namespace
