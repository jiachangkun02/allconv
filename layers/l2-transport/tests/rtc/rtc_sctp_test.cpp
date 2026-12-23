#ifdef _WIN32
#include <winsock2.h>
#else
#include <arpa/inet.h>
#include <poll.h>
#include <unistd.h>
#endif

#include "transport/rtc.hpp"

#include <gtest/gtest.h>
#include <rtc/rtc.hpp>
#include <array>
#include <atomic>
#include <cerrno>
#include <future>
#include <sstream>
#include <stdexcept>
#include <thread>

namespace {
using namespace meili::transport;
using namespace std::chrono_literals;

// Route both directions through one UDP socket. Discard other candidates so ICE
// cannot bypass the relay. Only forward packets between the two loopback ports.
std::string redirect(const std::string& sdp, std::uint16_t relay, sockaddr_in& peer) {
    std::istringstream input(sdp);
    std::string line, result;
    while (std::getline(input, line)) {
        if (!line.starts_with("a=candidate:")) {
            result += line + "\n";
            continue;
        }
        std::istringstream candidate(line);
        std::string name, component, protocol, priority, host;
        std::uint16_t port;
        if (!(candidate >> name >> component >> protocol >> priority >> host >> port) ||
            (protocol != "UDP" && protocol != "udp") || host != "127.0.0.1" || !port)
            continue;
        if (peer.sin_port) throw std::runtime_error("ambiguous UDP loopback candidate");
        peer.sin_family = AF_INET;
        peer.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        peer.sin_port = htons(port);
        result += name + " " + component + " UDP " + priority + " " + host + " " +
                  std::to_string(relay) + " typ host\r\n";
    }
    if (!peer.sin_port) throw std::runtime_error("missing UDP loopback candidate");
    return result;
}

TEST(rtc, sctp_retransmits_one_lost_message_during_concurrent_echo) {
#ifdef _WIN32
    WSADATA data{};
    ASSERT_EQ(WSAStartup(MAKEWORD(2, 2), &data), 0);
    rtc::scope_guard winsock([] { WSACleanup(); });
    using AddressSize = int;
#else
    using AddressSize = socklen_t;
#endif
    const auto fd = ::socket(AF_INET, SOCK_DGRAM, 0);
#ifdef _WIN32
    ASSERT_NE(fd, INVALID_SOCKET);
    rtc::scope_guard cleanup([fd] { ::closesocket(fd); });
#else
    ASSERT_GE(fd, 0);
    rtc::scope_guard cleanup([fd] { ::close(fd); });
#endif
    sockaddr_in relay{}, client{}, server{};
    relay.sin_family = AF_INET;
    relay.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    AddressSize len = sizeof(relay);
    ASSERT_EQ(::bind(fd, reinterpret_cast<const sockaddr*>(&relay), len), 0);
    ASSERT_EQ(::getsockname(fd, reinterpret_cast<sockaddr*>(&relay), &len), 0);
    const auto port = ntohs(relay.sin_port);
    RtcPeer a("127.0.0.1"), b("127.0.0.1");
    a.add_data_channel("recover");
    const auto offer = redirect(a.offer(5s), port, client);
    const auto answer = redirect(b.answer(offer, 5s), port, server);
    ASSERT_NE(client.sin_port, server.sin_port);

    std::atomic<bool> done{false}, armed{false};
    std::promise<void> dropped;
    auto lost = dropped.get_future();
    std::thread forward([&] {
        std::array<char, 65536> packet{};
        while (!done) {
            pollfd item{fd, POLLIN, 0};
#ifdef _WIN32
            const auto ready = WSAPoll(&item, 1, 20);
#else
            const auto ready = ::poll(&item, 1, 20);
            if (ready < 0 && errno == EINTR) continue;
#endif
            ASSERT_GE(ready, 0);
            if (!ready) continue;
            ASSERT_TRUE(item.revents & POLLIN);
            sockaddr_in from{};
            AddressSize size = sizeof(from);
            const auto n = ::recvfrom(fd, packet.data(), static_cast<int>(packet.size()), 0,
                                      reinterpret_cast<sockaddr*>(&from), &size);
            ASSERT_GE(n, 0);
            if (from.sin_addr.s_addr != relay.sin_addr.s_addr) continue;
            const bool outbound = from.sin_port == client.sin_port;
            if (!outbound && from.sin_port != server.sin_port) continue;
            // Drop exactly one DTLS application record large enough to hold the
            // test payload. No later DATA can trigger fast retransmit.
            if (outbound && n >= 768 && packet[0] == 23 && armed.exchange(false)) {
                dropped.set_value();
                continue;
            }
            const auto& to = outbound ? server : client;
            ASSERT_EQ(::sendto(fd, packet.data(), static_cast<int>(n), 0,
                               reinterpret_cast<const sockaddr*>(&to), sizeof(to)), n);
        }
    });
    rtc::scope_guard stop([&] {
        done = true;
        forward.join();
    });
    a.apply_answer(answer);
    struct Pair { RtcPeer left{"127.0.0.1"}, right{"127.0.0.1"}; };
    std::array<Pair, 4> others;
    std::vector<std::future<void>> traffic;
    for (auto& pair : others) {
        traffic.emplace_back(std::async(std::launch::async, [&pair] {
            pair.left.add_data_channel("busy");
            pair.left.apply_answer(pair.right.answer(pair.left.offer(5s), 5s));
            pair.left.wait_connected(5s);
            pair.right.wait_connected(5s);
        }));
    }
    a.wait_connected(5s);
    b.wait_connected(5s);
    for (auto& job : traffic) job.get();
    traffic.clear();
    const RtcMessage first = RtcBytes(768, std::byte{0x5a});
    armed = true;
    a.send(first);
    ASSERT_EQ(lost.wait_for(3s), std::future_status::ready);
    auto received = std::async(std::launch::async, [&] { return b.receive(5s); }).share();
    for (auto& pair : others) {
        traffic.emplace_back(std::async(std::launch::async, [&pair, received] {
            unsigned round = 0;
            do {
                const RtcMessage request = std::to_string(++round);
                pair.left.send(request);
                const auto echo = pair.right.receive(3s);
                ASSERT_EQ(echo, request);
                pair.right.send(*echo);
                ASSERT_EQ(pair.left.receive(3s), request);
            } while (received.wait_for(0ms) != std::future_status::ready);
        }));
    }
    for (auto& job : traffic) job.get();
    ASSERT_EQ(received.get(), first);
    const RtcMessage last = std::string("after retransmission");
    a.send(last);
    ASSERT_EQ(b.receive(3s), last);
    const auto stats = b.stats().data;
    EXPECT_EQ(stats.received, 2u);
    EXPECT_EQ(stats.dropped, 0u);
    EXPECT_EQ(stats.queued, 0u);
}
} // namespace
