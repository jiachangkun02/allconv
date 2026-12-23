#include "transport/rtc.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <future>
#include <iomanip>
#include <iostream>
#include <latch>
#include <stdexcept>
#include <string_view>

namespace {
using namespace meili::transport;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
constexpr std::size_t warmup = 32;

std::size_t number(std::string_view arg, std::size_t low, std::size_t high) {
    std::size_t value{};
    const auto [end, error] = std::from_chars(arg.data(), arg.data() + arg.size(), value);
    if (error != std::errc{} || end != arg.data() + arg.size() || value < low || value > high)
        throw std::invalid_argument("argument outside supported range");
    return value;
}

struct Pair {
    RtcPeer client{"127.0.0.1"}, server{"127.0.0.1"};
    std::vector<Clock::duration> rtts;
    Clock::time_point finished;

    void connect() {
        client.add_data_channel("echo");
        client.apply_answer(server.answer(client.offer(5s), 5s));
        client.wait_connected(5s);
        server.wait_connected(5s);
    }
};

// Include both connection identity and sequence, even for the smallest payload.
void stamp(RtcMessage& message, std::size_t sequence) {
    auto& bytes = std::get<RtcBytes>(message);
    for (unsigned i = 0; i < 4; ++i) bytes[i] = std::byte(sequence >> (8 * i));
}

void check(const RtcPeer& peer, std::uint64_t count, std::size_t bytes) {
    const auto stats = peer.stats();
    const auto& data = stats.data;
    if (!stats.connected || stats.send_backpressure || data.queued || data.dropped ||
        data.sent != count || data.received != count ||
        data.sent_bytes != count * bytes || data.received_bytes != count * bytes)
        throw std::runtime_error("inconsistent RTC delivery counters");
}

// One independent echo handler and one sliding-window caller per pair.
// Prepare buffers before releasing the workers and keep teardown outside timing.
void measure(std::vector<Pair>& pairs, std::size_t rounds, std::size_t bytes,
             std::size_t window, std::size_t offset) {
    std::latch ready(2 * pairs.size());
    std::vector<std::future<void>> jobs;
    jobs.reserve(2 * pairs.size());
    std::promise<void> start;
    auto gate = start.get_future().share();
    for (std::size_t id = 0; id < pairs.size(); ++id) {
        auto& pair = pairs[id];
        pair.rtts.resize(rounds);
        RtcMessage payload = RtcBytes(bytes, std::byte(id));
        jobs.emplace_back(std::async(std::launch::async, [&, gate, payload]() mutable {
            ready.count_down();
            gate.get();
            for (std::size_t i = 0; i < rounds; ++i) {
                auto request = pair.server.receive(5s);
                stamp(payload, offset + i);
                if (request != payload) throw std::runtime_error("missing or incorrect request");
                pair.server.send(*request);
            }
        }));
        jobs.emplace_back(std::async(std::launch::async, [&, gate, payload,
            sent = std::vector<Clock::time_point>(window)]() mutable {
            ready.count_down();
            gate.get();
            std::size_t next = 0;
            for (std::size_t i = 0; i < rounds; ++i) {
                while (next < rounds && next - i < window) {
                    stamp(payload, offset + next);
                    sent[next % window] = Clock::now();
                    pair.client.send(payload);
                    ++next;
                }
                auto reply = pair.client.receive(5s);
                const auto now = Clock::now();
                stamp(payload, offset + i);
                if (reply != payload) throw std::runtime_error("missing or incorrect reply");
                pair.rtts[i] = now - sent[i % window];
                pair.finished = now;
            }
        }));
    }
    ready.wait();
    const auto begin = Clock::now();
    start.set_value();
    for (auto& job : jobs) job.get();
    auto end = begin;
    std::vector<Clock::duration> samples;
    samples.reserve(pairs.size() * rounds);
    for (const auto& pair : pairs) {
        check(pair.client, rounds + offset, bytes);
        check(pair.server, rounds + offset, bytes);
        end = std::max(end, pair.finished);
        samples.insert(samples.end(), pair.rtts.begin(), pair.rtts.end());
    }
    if (!offset) return; // warmup
    std::sort(samples.begin(), samples.end());
    const auto percentile = [&](std::size_t p) {
        return std::chrono::duration<double, std::micro>(samples[(p * samples.size() - 1) / 100]).count();
    };
    const double seconds = std::chrono::duration<double>(end - begin).count();
    const auto messages = 2 * samples.size();
    std::cout << std::fixed << std::setprecision(3)
              << "pairs=" << pairs.size() << " rounds=" << rounds << " bytes=" << bytes
              << " window=" << window << " messages=" << messages << " seconds=" << seconds
              << " messages_per_s=" << messages / seconds
              << " payload_mbps=" << messages * bytes * 8.0 / seconds / 1e6
              << " rtt_p50_us=" << percentile(50) << " rtt_p95_us=" << percentile(95)
              << " rtt_p99_us=" << percentile(99) << " rtt_max_us=" << percentile(100) << '\n';
}
} // namespace

int main(int argc, char** argv) try {
    if (argc != 5) throw std::invalid_argument("expected four arguments");
    const auto count = number(argv[1], 1, 64);
    const auto rounds = number(argv[2], 1, 100000);
    const auto bytes = number(argv[3], 5, 65536);
    const auto window = number(argv[4], 1, 32);
    std::vector<Pair> pairs(count);
    std::vector<std::future<void>> connections;
    for (auto& pair : pairs)
        connections.emplace_back(std::async(std::launch::async, &Pair::connect, &pair));
    for (auto& connection : connections) connection.get();
    measure(pairs, warmup, bytes, window, 0);
    measure(pairs, rounds, bytes, window, warmup);
} catch (const std::exception& e) {
    std::cerr << e.what() << "\nUsage: rtc_data_benchmark PAIRS(1-64) ROUNDS(1-100000) "
                 "BYTES(5-65536) WINDOW(1-32)\n";
    return 1;
}
