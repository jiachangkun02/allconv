#include "transport/rtc.hpp"
#include "opus_packet.hpp"

#ifdef _WIN32
#include <cstdio>
#include <fcntl.h>
#include <io.h>
#endif
#include <iostream>
#include <span>
#include <stdexcept>
#include <string_view>

using namespace meili::transport;
using namespace std::chrono_literals;

namespace {
// NUL delimits complete SDP descriptions on the test's private pipes.
std::string exchange_sdp(const std::string& offer) {
    std::cout << offer << '\0' << std::flush;
    std::string answer;
    if (!std::getline(std::cin, answer, '\0')) throw std::runtime_error("missing SDP answer");
    return answer;
}

void audio(RtcPeer& peer, unsigned index) {
    const auto pt = peer.payload_type(RtcMedia::opus_audio);
    peer.send_rtp(RtcMedia::opus_audio, testing_detail::opus_packet(100 + index, index * 960, 101, pt));
}

void expect_reply(RtcPeer& peer, std::string_view text) {
    const auto bytes = std::as_bytes(std::span(text));
    if (peer.receive(5s) != RtcMessage(RtcBytes(bytes.begin(), bytes.end())))
        throw std::runtime_error("wrong binary reply");
}

void check_path(RtcPeer& peer, bool tcp) {
    peer.wait_connected(5s);
    peer.wait_data_channel(3s);
    const auto stats = peer.stats();
    if (!stats.path_known || stats.tcp != tcp) throw std::runtime_error("incorrect selected ICE transport");
    const std::string protocol = tcp ? "tcp" : "udp";
    peer.send(protocol);
    expect_reply(peer, protocol);
}
} // namespace

int main(int argc, char** argv) try {
#ifdef _WIN32
    // SDP already contains CRLF. Preserve the exact bytes on both pipes.
    if (_setmode(_fileno(stdin), _O_BINARY) == -1 || _setmode(_fileno(stdout), _O_BINARY) == -1)
        throw std::runtime_error("could not configure binary SDP pipes");
#endif
    const bool media = argc == 2 && std::string_view(argv[1]) == "--opus";
    if (argc != 1 && !media) throw std::invalid_argument("expected --opus");
    RtcConfig config;
    config.enable_ice_tcp = true;
    RtcPeer peer("127.0.0.1", config);
    peer.add_data_channel("events");
    if (media) peer.add_send_track(RtcMedia::opus_audio, 101);
    peer.apply_answer(exchange_sdp(peer.offer(3s)));
    check_path(peer, false);
    if (media) {
        peer.wait_track(RtcMedia::opus_audio, 3s);
        audio(peer, 0);
        expect_reply(peer, "opus");
        peer.pause_audio(2, 10s);
        audio(peer, 1);
    }
    const auto restart = peer.restart_offer(3s);
    if (media) audio(peer, 2);
    peer.apply_restart_answer({restart.generation, exchange_sdp(restart.sdp)});
    check_path(peer, true);
    if (media) {
        // The data echo confirms the remote endpoint selected TCP too.
        peer.resume_audio();
        audio(peer, 3);
        expect_reply(peer, "opus");
        const auto stats = peer.stats();
        if (stats.audio.sent != 4 || stats.audio_buffer.sent != 2 || stats.audio_buffer.pending)
            throw std::runtime_error("missing Opus packets after ICE restart");
    }
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
