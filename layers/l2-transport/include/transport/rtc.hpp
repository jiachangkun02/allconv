#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>

namespace meili::transport {

using RtcBytes = std::vector<std::byte>;
using RtcMessage = std::variant<std::string, RtcBytes>;
enum class RtcMedia { opus_audio, h264_video, vp8_video };

// A borrowed view of one complete, decrypted RTP packet. Keep the packet
// alive and unchanged until the payload has been consumed.
struct RtcRtpView {
    std::uint16_t sequence;
    std::uint32_t timestamp, ssrc;
    int payload_type;
    bool marker;
    std::span<const std::uint8_t> payload; // Excludes CSRCs, extensions and padding.
};

[[nodiscard]] RtcRtpView parse_rtp(const RtcBytes& packet);
RtcRtpView parse_rtp(const RtcBytes&&) = delete;

enum class RtcIceState { initial, checking, connected, completed, failed, disconnected, closed };
enum class RtcFailure { none, no_local_candidate, connection, channel, reliable_overflow };

// Server hosts can be names, IPv4 addresses or IPv6 literals (with or without
// square brackets). Supply the port separately for both STUN and TURN.
struct RtcStunServer {
    std::string host;
    std::uint16_t port = 3478;
};
struct RtcTurnServer {
    std::string host;
    std::uint16_t port = 3478;
    std::string username, password;
};
struct RtcConfig {
    std::optional<RtcStunServer> stun;
    std::vector<RtcTurnServer> turn; // Up to two authenticated TURN/UDP servers.
    bool relay_only = false;
    bool enable_ice_tcp = false; // Active ICE-TCP, not TURN/TCP.
    std::size_t send_buffer_bytes = 4 * 1024 * 1024;
};

// Units are whole messages for data and complete RTP packets for media.
struct RtcFlowStats {
    std::uint64_t sent = 0, sent_bytes = 0;
    std::uint64_t received = 0, received_bytes = 0;
    std::uint64_t dropped = 0; // oldest RTP packets evicted locally
    std::size_t queued = 0;
};

// Counters cover only Opus RTP accepted while outgoing audio was paused.
struct RtcAudioBufferStats {
    bool active = false;
    std::size_t pending = 0; // Includes a packet being flushed.
    std::uint64_t accepted = 0, sent = 0, evicted = 0, expired = 0, discarded = 0;
};

struct RtcStats {
    RtcFlowStats data, audio, video;
    RtcIceState ice = RtcIceState::initial;
    RtcFailure failure = RtcFailure::none;
    std::uint64_t ice_changes = 0, sdp_rejections = 0, send_backpressure = 0;
    std::size_t buffered_bytes = 0;
    bool connected = false, closed = false; // Same readiness as wait_connected().
    // Path details can be unavailable while a description is being exchanged.
    bool path_known = false, local_relay = false, tcp = false;
    RtcAudioBufferStats audio_buffer;
};

struct RtcRestart {
    std::uint64_t generation = 0;
    std::string sdp;
};

// Signaling is supplied by the application. Only the original offerer initiates a restart.
// Calls waiting for the network are bounded. Keep the handle alive across calls.
class RtcPeer {
public:
    // An optional numeric local address restricts ICE host candidate gathering.
    explicit RtcPeer(std::string bind_address = {});
    RtcPeer(std::string bind_address, RtcConfig config);
    ~RtcPeer();
    RtcPeer(const RtcPeer&) = delete;
    RtcPeer& operator=(const RtcPeer&) = delete;

    // Configure the offering peer before offer(). The answering peer receives
    // the data channel automatically. Configure the same codec on both peers
    // before negotiation to send RTP in both directions.
    void add_data_channel(const std::string& label);
    // After connection, append a new media kind and repeat offer/answer in the same roles.
    void add_send_track(RtcMedia media, std::uint32_t ssrc);

    // SDP includes the gathered ICE candidates. Transfer it verbatim.
    // An inactive or rejected media section ends only the corresponding track.
    std::string offer(std::chrono::milliseconds timeout);
    std::string answer(const std::string& offer_sdp, std::chrono::milliseconds timeout);
    void apply_answer(const std::string& answer_sdp);

    // Exchange the generation together with its SDP. A lost offer/answer may
    // be retransmitted unchanged. Wait for both peers before resuming writes.
    [[nodiscard]] static bool supports_ice_restart() noexcept;
    RtcRestart restart_offer(std::chrono::milliseconds timeout,
                             std::optional<std::string> bind_address = {});
    RtcRestart answer_restart(const RtcRestart& offer, std::chrono::milliseconds timeout,
                              std::optional<std::string> bind_address = {});
    void apply_restart_answer(const RtcRestart& answer);
    // Includes the reliable DataChannel OPEN/ACK when negotiated. Media-only
    // sessions need just the transport. Use wait_track for each media track.
    void wait_connected(std::chrono::milliseconds timeout);

    // Retire this peer and renegotiate on the returned one. Keep the original
    // SSRCs and the offerer's channel label. No queued messages are replayed.
    [[nodiscard]] std::unique_ptr<RtcPeer> reconnect(
        std::optional<std::string> bind_address = {}, std::optional<RtcConfig> config = {});

    void wait_data_channel(std::chrono::milliseconds timeout);
    void wait_track(RtcMedia media, std::chrono::milliseconds timeout);
    void send(const RtcMessage& message);
    std::optional<RtcMessage> receive(std::chrono::milliseconds timeout);

    // Complete RTP packets, including their header. The payload type is
    // negotiated in SDP. Local offers use Opus 111, H.264 96 and VP8 97.
    int payload_type(RtcMedia media) const;
    // On full reconnect the first sequence follows the last sent on this SSRC.
    // Later packets retain the same offset. The caller owns the timestamp clock.
    // While paused, success for Opus means local admission, not transmission.
    void send_rtp(RtcMedia media, const RtcBytes& packet);
    std::optional<RtcBytes> receive_rtp(RtcMedia media, std::chrono::milliseconds timeout);
    // Optional: pause before changing paths, keep feeding send_rtp, then resume
    // after BOTH peers are ready. Retain the newest 1..64 packets for max_age.
    // Resume sends unexpired packets in order. Cancel exits without sending.
    void pause_audio(std::size_t max_packets, std::chrono::milliseconds max_age);
    void resume_audio();
    void cancel_audio_pause();

    [[nodiscard]] RtcStats stats() const;
    void close();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace meili::transport
