#include "transport/rtc.hpp"
#include "opus_packet.hpp"

#include <gtest/gtest.h>
#include <juice/juice.h>
#include <rtc/rtc.hpp>
#ifdef __linux__
#include <arpa/inet.h>
#include <future>
#include <poll.h>
#include <unistd.h>
#endif

#if !defined(RTC_HAS_ICE_RESTART) || !defined(RTC_HAS_STRICT_RELAY)
#error "MEILI_TEST_TURN needs the build from third_party/libdatachannel/build.sh"
#endif

namespace {
using namespace meili::transport;
using namespace std::chrono_literals;

// livekit/livekit@8a74bad test/singlenode_test.go TestTurnRelay and TestTurnAuthFailure.
// A relay address in the SDP is insufficient: check the nominated path and delivery.
class LocalTurn : public ::testing::Test {
protected:
    std::unique_ptr<juice_server_t, decltype(&juice_server_destroy)> server{nullptr, juice_server_destroy};
    RtcConfig config;
    void SetUp() override { start("127.0.0.1"); }

    void start(const char* host) {
        juice_server_credentials_t user{"peer", "local-test-password", 4};
        juice_server_config_t params{};
        params.credentials = &user;
        params.credentials_count = 1;
        params.bind_address = params.external_address = host;
        params.realm = "loopback";
        server.reset(juice_server_create(&params));
        ASSERT_NE(server, nullptr);
        const auto port = juice_server_get_port(server.get());
        ASSERT_NE(port, 0);
        config.stun = RtcStunServer{host, port};
        config.turn.push_back({host, port, user.username, user.password});
        config.relay_only = true;
    }
};

class LocalTurnIPv6 : public LocalTurn {
    void SetUp() override { start("::1"); }
};

// LiveKit TestIceServersForParticipantIPv6TURNServer and the gathering wait
// in #5381. The complete answer must contain the relay before we signal it.
TEST_F(LocalTurnIPv6, answer_gathers_a_relay_with_bare_and_bracketed_hosts) {
    for (auto host : {"::1", "[::1]"}) {
        SCOPED_TRACE(host);
        config.turn.front().host = host;
        RtcPeer caller("::1"), callee("::1", config);
        caller.add_data_channel("events");
        const auto answer = callee.answer(caller.offer(5s), 5s);
        ASSERT_NE(answer.find(" typ relay"), std::string::npos);
        EXPECT_EQ(answer.find(" typ host"), std::string::npos);
        caller.apply_answer(answer);
        caller.wait_connected(5s);
        callee.wait_connected(5s);
        EXPECT_TRUE(callee.stats().local_relay);
        caller.send(std::string("IPv6"));
        EXPECT_EQ(callee.receive(3s), RtcMessage(std::string("IPv6")));
    }
}

TEST_F(LocalTurn, reconnect_switches_from_direct_to_nominated_relay) {
    RtcPeer caller("127.0.0.1"), callee("127.0.0.1");
    caller.add_data_channel("events");
    caller.apply_answer(callee.answer(caller.offer(5s), 5s));
    caller.wait_data_channel(5s);
    callee.wait_data_channel(5s);
    caller.wait_connected(3s);
    ASSERT_TRUE(caller.stats().path_known);
    ASSERT_FALSE(caller.stats().local_relay);
    auto a = caller.reconnect({}, config);
    auto b = callee.reconnect();
    auto offer = a->offer(5s);
    EXPECT_EQ(offer.find(" typ host"), std::string::npos);
    EXPECT_EQ(offer.find("local-test-password"), std::string::npos);
    a->apply_answer(b->answer(offer, 5s));
    a->wait_data_channel(5s);
    b->wait_data_channel(5s);
    a->wait_connected(3s);
    EXPECT_TRUE(a->stats().local_relay);
    a->send(std::string("through TURN"));
    EXPECT_EQ(b->receive(3s), RtcMessage(std::string("through TURN")));
}

TEST_F(LocalTurn, ice_restart_keeps_buffered_opus_on_the_nominated_relay) {
    constexpr auto audio = RtcMedia::opus_audio;
    RtcPeer caller("127.0.0.1", config), callee("127.0.0.1");
    caller.add_data_channel("events");
    caller.add_send_track(audio, 101);
    caller.apply_answer(callee.answer(caller.offer(5s), 5s));
    caller.wait_connected(5s);
    callee.wait_connected(5s);
    caller.wait_track(audio, 3s);
    callee.wait_track(audio, 3s);
    ASSERT_TRUE(caller.stats().local_relay);
    using testing_detail::opus_packet;
    caller.send_rtp(audio, opus_packet(1, 960));
    ASSERT_EQ(callee.receive_rtp(audio, 3s), opus_packet(1, 960));
    caller.pause_audio(2, 10s);
    auto offer = caller.restart_offer(5s, "127.0.0.2");
    ASSERT_NE(offer.sdp.find(" typ relay"), std::string::npos);
    ASSERT_EQ(offer.sdp.find(" typ host"), std::string::npos);
    ASSERT_EQ(offer.sdp.find(" typ srflx"), std::string::npos);
    caller.send_rtp(audio, opus_packet(2, 1920));
    caller.apply_restart_answer(callee.answer_restart(offer, 5s));
    caller.wait_connected(5s);
    callee.wait_connected(5s);
    ASSERT_TRUE(caller.stats().local_relay);
    caller.resume_audio();
    caller.send_rtp(audio, opus_packet(3, 2880));
    EXPECT_EQ(callee.receive_rtp(audio, 3s), opus_packet(2, 1920));
    EXPECT_EQ(callee.receive_rtp(audio, 3s), opus_packet(3, 2880));
    EXPECT_EQ(caller.stats().audio_buffer.sent, 1u);
    callee.send(std::string("relay"));
    EXPECT_EQ(caller.receive(3s), RtcMessage(std::string("relay")));
}

TEST_F(LocalTurn, stun_only_gathers_a_reflexive_candidate) {
    config.turn.clear();
    config.relay_only = false;
    RtcPeer a("127.0.0.1", config);
    a.add_data_channel("events");
    const auto offer = a.offer(5s);
    EXPECT_NE(offer.find(" typ srflx"), std::string::npos);
    EXPECT_EQ(offer.find(" typ relay"), std::string::npos);
}

TEST_F(LocalTurn, bad_credentials_never_fall_back_to_host) {
    config.turn.front().password = "wrong";
    RtcPeer peer("127.0.0.1", config);
    peer.add_data_channel("events");
    EXPECT_THROW(peer.offer(5s), std::runtime_error);
    EXPECT_EQ(peer.stats().failure, RtcFailure::no_local_candidate);
    EXPECT_FALSE(peer.stats().connected);
}

#ifdef __linux__
// LiveKit #5381. Hold the STUN response until close, so the test knows the
// complete answer is still waiting on ICE without a timing guess.
TEST(rtc, close_interrupts_answer_gathering) {
    const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    ASSERT_GE(fd, 0);
    rtc::scope_guard cleanup([fd] { ::close(fd); });
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(addr);
    ASSERT_EQ(::bind(fd, reinterpret_cast<const sockaddr*>(&addr), len), 0);
    ASSERT_EQ(::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len), 0);

    RtcConfig config;
    config.stun = RtcStunServer{"127.0.0.1", ntohs(addr.sin_port)};
    RtcPeer caller("127.0.0.1"), callee("127.0.0.1", config);
    caller.add_data_channel("events");
    const auto offer = caller.offer(3s);
    auto pending = std::async(std::launch::async, [&] { return callee.answer(offer, 6s); });
    pollfd request{fd, POLLIN, 0};
    ASSERT_EQ(::poll(&request, 1, 2000), 1);
    ASSERT_TRUE(request.revents & POLLIN);
    EXPECT_EQ(pending.wait_for(0ms), std::future_status::timeout);
    callee.close();
    ASSERT_EQ(pending.wait_for(1500ms), std::future_status::ready);
    EXPECT_THROW(pending.get(), std::logic_error);
    EXPECT_TRUE(callee.stats().closed);
}
#endif
} // namespace
