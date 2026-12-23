#include "transport/rtc.hpp"

#include "audio_buffer.hpp"
#include "bundle_receiver.hpp"
#include "sdp_limits.hpp"

#include <rtc/rtc.hpp>
#ifdef MEILI_RTC_TEST_WAITS
#include "rtc_wait_observer.hpp"
namespace meili::transport::testing_detail {
thread_local std::latch* receive_waiting = nullptr;
}
#endif

#include <algorithm>
#include <array>
#include <cctype>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <stdexcept>
#include <system_error>
#include <utility>

#if !RTC_ENABLE_MEDIA
#error "MEILI_ENABLE_WEBRTC needs libdatachannel built with media support"
#endif

namespace meili::transport {
namespace {
using namespace std::chrono_literals;
using Type = rtc::Description::Type;
using Direction = rtc::Description::Direction;
using Milliseconds = std::chrono::milliseconds;
constexpr std::size_t max_message = 64 * 1024;
constexpr std::size_t max_pending = 64;
constexpr size_t data_slot = 0;
struct Codec {
    RtcMedia kind;
    const char* name;
    const char* type;
    int rate;
    int pt;
};
constexpr std::array codecs{
    Codec{RtcMedia::opus_audio, "opus", "audio", 48000, 111},
    Codec{RtcMedia::h264_video, "h264", "video", 90000, 96},
    Codec{RtcMedia::vp8_video, "vp8", "video", 90000, 97}
};

size_t index(RtcMedia kind) {
    for (size_t i = 0; i < codecs.size(); ++i)
        if (codecs[i].kind == kind) return i + 1;
    throw std::invalid_argument("unknown RTC codec");
}
struct Slot {
    std::shared_ptr<rtc::Channel> channel;
    bool ready = false;
    bool ended = false;
    int pt = -1;
    std::uint32_t send_ssrc = 0;
    std::size_t max_packet = 0;
    std::deque<RtcMessage> messages;
};
struct Shared {
    std::mutex mutex;
    std::condition_variable changed;
    std::array<Slot, codecs.size() + 1> slots;
    bool gathered = false;
    bool transport_connected = false;
    bool expects_data = false;
    bool restarting = false;
    bool closed = false;
    std::string error;
    RtcStats counters;
    detail::AudioBuffer audio_buffer;

    // libdatachannel announces Connected before it sends the DataChannel OPEN.
    // Retiring the ICE path during OPEN/ACK can strand the channel on both ends.
    bool established() const {
        const auto& data = slots[data_slot];
        return transport_connected && error.empty() && (!expects_data || (data.ready && !data.ended));
    }
    void end_slot(size_t i) {
        slots[i].ended = true;
        if (i == index(RtcMedia::opus_audio)) audio_buffer.cancel();
    }
    void finish(RtcIceState state) {
        if (closed) return;
        closed = true;
        audio_buffer.cancel();
        transport_connected = false;
        if (counters.ice != state) ++counters.ice_changes;
        counters.ice = state;
    }
    RtcFlowStats& flow(size_t i) {
        if (i == data_slot) return counters.data;
        return codecs[i - 1].kind == RtcMedia::opus_audio ? counters.audio : counters.video;
    }
    void fail(RtcFailure reason, std::string message) {
        if (closed || !error.empty()) return;
        audio_buffer.cancel();
        counters.failure = reason;
        error = std::move(message);
    }
};
using Weak = std::weak_ptr<Shared>;

template<class F> void update(const Weak& weak, F f) {
    if (auto s = weak.lock()) {
        {
            std::lock_guard lock(s->mutex);
            f(*s);
        }
        s->changed.notify_all();
    }
}
void check_timeout(Milliseconds timeout) {
    if (timeout < 0ms) throw std::invalid_argument("negative RTC timeout");
}

// libdatachannel takes host and port separately. Keep IPv6 brackets in URLs
// only, so the resolver receives the same literal for ::1 and [::1].
std::string ice_server_host(const std::string& host) {
    if (host.find_first_of("[]") == std::string::npos) return host;
    if (!host.starts_with('[') || !host.ends_with(']') ||
        host.find_first_of("[]", 1) != host.size() - 1 || host.find(':') == std::string::npos)
        throw std::invalid_argument("invalid bracketed RTC ICE server host");
    return host.substr(1, host.size() - 2);
}

template<class F> void wait(Shared& s, std::unique_lock<std::mutex>& lock,
                            Milliseconds timeout, F ready) {
    check_timeout(timeout);
    if (!s.changed.wait_for(lock, timeout, [&] { return s.closed || !s.error.empty() || ready(); }))
        throw std::system_error(std::make_error_code(std::errc::timed_out), "RTC wait");
    if (!s.error.empty()) throw std::runtime_error(s.error);
}

void deliver(const Weak& weak, size_t i, RtcMessage message) {
    update(weak, [&](Shared& s) {
        auto& slot = s.slots[i];
        if (s.closed || slot.ended || !s.error.empty()) return;
        if (slot.messages.size() >= max_pending) {
            if (i == data_slot) {
                s.fail(RtcFailure::reliable_overflow, "RTC reliable receive queue overflow");
                return;
            }
            slot.messages.pop_front();
            ++s.flow(i).dropped;
        }
        slot.messages.emplace_back(std::move(message));
        auto& flow = s.flow(i);
        ++flow.received;
        flow.received_bytes += std::visit([](const auto& v) { return v.size(); }, slot.messages.back());
        flow.queued = slot.messages.size();
    });
}

void attach(const std::shared_ptr<Shared>& shared, size_t i,
            const std::shared_ptr<rtc::Channel>& channel) {
    {
        std::lock_guard lock(shared->mutex);
        if (shared->closed || shared->slots[i].channel) throw std::logic_error("RTC slot unavailable");
        shared->slots[i].channel = channel;
    }
    Weak weak = shared;
    auto opened = [weak, i] { update(weak, [i](Shared& s) { s.slots[i].ready = true; }); };
    auto closed = [weak, i] { update(weak, [i](Shared& s) { s.end_slot(i); }); };
    channel->onOpen(opened);
    channel->onClosed(closed);
    channel->onError([weak](std::string error) {
        update(weak, [&](Shared& s) { s.fail(RtcFailure::channel, "RTC channel: " + error); });
    });
    channel->onMessage([weak, i](rtc::message_variant message) {
        std::visit([&](auto&& payload) { deliver(weak, i, std::move(payload)); }, std::move(message));
    });
    // Remote channels may arrive already open.
    if (channel->isOpen()) opened();
    if (channel->isClosed()) closed();
}

bool media_stopped(const rtc::Description::Entry& entry) {
    return entry.isRemoved() || entry.direction() == Direction::Inactive;
}

rtc::Description::Media rejected_media(rtc::Description::Media media) {
    media.markRemoved();
    media.setDirection(Direction::Inactive);
    return media;
}

bool same_codec(const rtc::Description::Media& media, const Codec& codec, int pt) {
    const auto* map = media.rtpMap(pt);
    if (!map || media.type() != codec.type || map->clockRate != codec.rate) return false;
    std::string name = map->format;
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return std::tolower(c); });
    return name == codec.name;
}

} // namespace

RtcRtpView parse_rtp(const RtcBytes& packet) {
    auto u = [&](size_t p) { return std::to_integer<unsigned>(packet[p]); };
    if (packet.size() < 12 || (u(0) >> 6) != 2)
        throw std::invalid_argument("invalid RTP version or size");
    auto word = [&](size_t p) { return (u(p) << 8) | u(p + 1); };
    auto dword = [&](size_t p) { return (std::uint32_t(word(p)) << 16) | word(p + 2); };
    size_t header = 12 + 4 * (u(0) & 15);
    if ((u(0) & 0x10) != 0) {
        if (packet.size() < header + 4) throw std::invalid_argument("short RTP extension");
        header += 4 + 4 * word(header + 2);
    }
    if (header > packet.size()) throw std::invalid_argument("short RTP header");
    const auto padding = (u(0) & 0x20) ? u(packet.size() - 1) : 0u;
    if (((u(0) & 0x20) && !padding) || padding > packet.size() - header)
        throw std::invalid_argument("invalid RTP padding");
    return {static_cast<std::uint16_t>(word(2)), dword(4), dword(8),
            int(u(1) & 0x7f), (u(1) & 0x80) != 0,
            {reinterpret_cast<const std::uint8_t*>(packet.data() + header), packet.size() - header - padding}};
}

struct RtcPeer::Impl {
    std::shared_ptr<Shared> shared = std::make_shared<Shared>();
    std::shared_ptr<rtc::PeerConnection> pc;
    std::shared_mutex signaling;
    std::mutex sending;
    std::array<std::uint32_t, codecs.size() + 1> sources{};
    std::array<std::uint32_t, codecs.size() + 1> offered_sources{};
    enum class Phase { initial, offering, answering, established, restarting };
    Phase phase = Phase::initial;
    std::optional<std::string> channel_label;
    struct Sequence {
        std::optional<std::uint16_t> last;
        std::uint16_t offset = 0;
        bool resume = false;
    };
    std::array<Sequence, codecs.size() + 1> sequences{};
    bool offerer = false;
    std::string bound_address;
    RtcRestart last_local{};
    std::string last_remote;
    std::array<std::shared_ptr<rtc::Track>, codecs.size() + 1> tracks{};

    RtcConfig options;
    Impl(const std::string& bind_address, RtcConfig settings)
        : bound_address(bind_address), options(std::move(settings)) {
        rtc::Configuration config;
        auto invalid = [](const std::string& s) { return s.empty() || s.find('\0') != s.npos; };
        if (options.send_buffer_bytes == 0 || options.send_buffer_bytes > max_pending * max_message)
            throw std::invalid_argument("RTC send budget must be between 1 byte and 4 MiB");
        if (options.stun) {
            const auto& stun = *options.stun;
            if (invalid(stun.host) || !stun.port) throw std::invalid_argument("invalid RTC STUN server");
            config.iceServers.emplace_back(ice_server_host(stun.host), stun.port);
        }
        if (options.turn.size() > 2 || (options.relay_only && options.turn.empty()))
            throw std::invalid_argument("invalid RTC TURN server count");
        for (const auto& turn : options.turn) {
            if (invalid(turn.host) || !turn.port || invalid(turn.username) || invalid(turn.password))
                throw std::invalid_argument("invalid RTC TURN server");
            config.iceServers.emplace_back(ice_server_host(turn.host), turn.port, turn.username, turn.password);
        }
        if (options.relay_only) {
#ifdef RTC_HAS_STRICT_RELAY
            config.iceTransportPolicy = rtc::TransportPolicy::Relay;
#else
            throw std::system_error(std::make_error_code(std::errc::operation_not_supported),
                                    "RTC backend cannot enforce relay-only ICE");
#endif
        }
        config.enableIceTcp = options.enable_ice_tcp;
        // A data-only connection may gain its first SRTP track on a later offer.
        config.forceMediaTransport = true;
        if (!bind_address.empty()) config.bindAddress = bind_address;
        config.disableAutoNegotiation = true;
        config.maxMessageSize = max_message;
        pc = std::make_shared<rtc::PeerConnection>(std::move(config));
        Weak weak = shared;
        pc->onGatheringStateChange([weak](rtc::PeerConnection::GatheringState state) {
            if (state == rtc::PeerConnection::GatheringState::Complete)
                update(weak, [](Shared& s) { s.gathered = true; });
        });
        pc->onIceStateChange([weak](rtc::PeerConnection::IceState state) {
            using Ice = rtc::PeerConnection::IceState;
            update(weak, [state](Shared& s) {
                if (s.closed) return;
                auto& next = s.counters.ice;
                const auto previous = next;
                switch (state) {
                    case Ice::New: next = RtcIceState::initial; break;
                    case Ice::Checking: next = RtcIceState::checking; break;
                    case Ice::Connected: next = RtcIceState::connected; break;
                    case Ice::Completed: next = RtcIceState::completed; break;
                    case Ice::Failed: next = RtcIceState::failed; break;
                    case Ice::Disconnected: next = RtcIceState::disconnected; break;
                    case Ice::Closed: next = RtcIceState::closed; break;
                }
                if (next != previous) ++s.counters.ice_changes;
            });
        });
        pc->onStateChange([weak](rtc::PeerConnection::State state) {
            using State = rtc::PeerConnection::State;
            update(weak, [state](Shared& s) {
                if (s.closed) return;
                s.transport_connected = state == State::Connected;
                if (s.transport_connected) s.restarting = false;
                if (state == State::Failed) s.fail(RtcFailure::connection, "RTC peer connection failed");
                if (state == State::Disconnected) s.finish(RtcIceState::disconnected);
                if (state == State::Closed) s.finish(RtcIceState::closed);
            });
        });
        pc->onDataChannel([weak](std::shared_ptr<rtc::DataChannel> ch) {
            auto s = weak.lock();
            const auto r = ch->reliability();
            if (s && !r.unordered && !r.maxPacketLifeTime && !r.maxRetransmits) {
                try { attach(s, data_slot, ch); return; }
                catch (const std::logic_error&) { /* Extra or late incoming channel. */ }
            }
            ch->close();
        });
    }
    void require_phase(Phase expected) const {
        std::lock_guard lock(shared->mutex);
        if (phase != expected || shared->closed) throw std::logic_error("RTC signaling phase");
    }
    void require_negotiation(bool as_offerer) const {
        if (phase == Phase::initial) return require_phase(Phase::initial);
        require_phase(Phase::established);
        if (as_offerer != offerer || pc->state() != rtc::PeerConnection::State::Connected)
            throw std::logic_error("RTC negotiation role or connection state");
    }
    rtc::Description parse_remote(const std::string& sdp, Type type, bool restart = false) const {
        try {
            detail::check_remote_sdp(sdp);
            rtc::Description remote(sdp, type);
            std::set<std::string> mids;
            for (int i = 0; i < remote.mediaCount(); ++i) {
                auto mid = std::visit([](auto* entry) { return entry->mid(); }, remote.media(i));
                if (mid.empty() || !mids.insert(std::move(mid)).second)
                    throw std::invalid_argument("empty or duplicate RTC media identifier");
            }
            if (auto old = pc->remoteDescription()) check_update(*old, remote, restart);
            return remote;
        } catch (const std::logic_error&) {
            std::lock_guard lock(shared->mutex);
            ++shared->counters.sdp_rejections;
            throw;
        }
    }
    void sent(size_t i, size_t bytes, bool buffered = false) {
        std::lock_guard lock(shared->mutex);
        auto& flow = shared->flow(i);
        ++flow.sent;
        flow.sent_bytes += bytes;
        if (buffered) shared->audio_buffer.complete(true);
    }
    void begin_restart(const std::optional<std::string>& address) {
#ifdef RTC_HAS_ICE_RESTART
        {
            // Quiesce old-path sends. Paused audio can then enqueue while ICE
            // is replaced, without waiting for signaling or candidate gathering.
            std::lock_guard sending_lock(sending);
            std::lock_guard lock(shared->mutex);
            if (!shared->established())
                throw std::logic_error("RTC restart requires a connected peer");
            shared->transport_connected = shared->gathered = false;
            shared->restarting = true;
        }
        try {
            auto bind = address.value_or(bound_address);
            pc->restartIce(bind.empty() ? std::nullopt : std::make_optional(bind));
            bound_address = std::move(bind);
        } catch (...) {
            update(shared, [](Shared& s) { s.fail(RtcFailure::connection, "RTC restart failed"); });
            throw;
        }
#else
        (void)address;
        throw std::system_error(std::make_error_code(std::errc::operation_not_supported));
#endif
    }
    // Existing tracks retain their DTLS identity, direction and negotiated codec.
    // A re-offer may append tracks. A restart may retire a media section in place.
    static void check_update(rtc::Description& old, rtc::Description& next, bool restart) {
        if (!old.fingerprint() || !next.fingerprint() ||
            old.fingerprint()->algorithm != next.fingerprint()->algorithm ||
            old.fingerprint()->value != next.fingerprint()->value || old.role() != next.role() ||
            !next.iceUfrag() || next.iceUfrag()->empty() || !next.icePwd() || next.icePwd()->empty() ||
            (next.iceUfrag() != old.iceUfrag()) != restart ||
            (next.icePwd() != old.icePwd()) != restart || next.candidates().empty() ||
            (!next.hasApplication() && !next.hasAudioOrVideo()) ||
            (restart ? next.mediaCount() != old.mediaCount() : next.mediaCount() <= old.mediaCount()))
            throw std::invalid_argument("invalid RTC description update");
        for (int i = 0; i < old.mediaCount(); ++i) {
            auto entry = [](auto* m) -> const rtc::Description::Entry& { return *m; };
            auto previous = old.media(i);
            auto& a = std::visit(entry, previous);
            auto& b = std::visit(entry, next.media(i));
            if (std::string(a) == std::string(b)) continue;
            if (restart && !a.isRemoved() && b.isRemoved()) {
                auto* media = std::get_if<rtc::Description::Media*>(&previous);
                if (media && std::string(rejected_media(**media)) == std::string(b)) continue;
            }
            throw std::invalid_argument("RTC update changed an existing media section");
        }
    }
    void add_track(size_t i, rtc::Description::Media description, int pt, std::uint32_t ssrc) {
        if (ssrc) description.addSSRC(ssrc, "meili", "meili", description.mid());
        auto track = pc->addTrack(std::move(description));
        tracks[i] = track;
        track->setMediaHandler(std::make_shared<rtc::RtcpReceivingSession>());
        const auto max_packet = track->maxMessageSize();
        {
            std::lock_guard lock(shared->mutex);
            shared->slots[i].pt = pt;
            shared->slots[i].send_ssrc = ssrc;
            shared->slots[i].max_packet = max_packet;
        }
        attach(shared, i, track);
    }
    void configure_remote(rtc::Description& remote) {
        unsigned media_lines = 0;
        std::vector<detail::ReceiveRoute> routes;
        for (int n = 0; n < remote.mediaCount(); ++n) {
            auto entry = remote.media(n);
            auto* ptr = std::get_if<rtc::Description::Media*>(&entry);
            if (!ptr) continue;
            ++media_lines;
            auto& media = **ptr;
            if (media_stopped(media) || media.direction() == Direction::RecvOnly) continue;
            for (size_t i = 1; i < tracks.size(); ++i) {
                auto& track = tracks[i];
                if (!track || media.mid() != track->mid()) continue;
                auto local = track->description();
                int mid_id = 0;
                const auto remote_ids = media.extIds();
                for (int id : local.extIds()) {
                    if (std::find(remote_ids.begin(), remote_ids.end(), id) == remote_ids.end()) continue;
                    auto* ext = media.extMap(id);
                    if (ext->uri == detail::mid_uri && local.extMap(id)->uri == detail::mid_uri &&
                        ext->direction != Direction::RecvOnly && ext->direction != Direction::Inactive)
                        mid_id = id;
                }
                auto recv = std::static_pointer_cast<rtc::RtcpReceivingSession>(track->getMediaHandler());
                routes.push_back({media.mid(), mid_id, shared->slots[i].pt, media.getSSRCs(), {},
                                  std::move(recv), [weak = Weak(shared), i](rtc::binary packet) {
                                      deliver(weak, i, std::move(packet));
                                  }});
            }
        }
        if (media_lines > 1 && !routes.empty())
            pc->setMediaHandler(std::make_shared<detail::BundleReceiver>(std::move(routes)));
        else
            pc->setMediaHandler(nullptr);
        std::lock_guard lock(shared->mutex);
        shared->expects_data = remote.hasApplication();
    }
    void apply_restart(rtc::Description remote) {
        // libdatachannel prefers the existing local track when it builds the
        // answer. Keep the rejected MID in that description and end its I/O.
        bool retired = false;
        for (int n = 0; n < remote.mediaCount(); ++n) {
            auto entry = remote.media(n);
            auto* media = std::get_if<rtc::Description::Media*>(&entry);
            if (!media || !(*media)->isRemoved()) continue;
            for (size_t i = 1; i < tracks.size(); ++i) {
                auto& track = tracks[i];
                if (!track || track->isClosed() || track->mid() != (*media)->mid()) continue;
                track->setDescription(rejected_media(track->description()));
                track->close();
                // Retire queued media even if the backend's close callback is deferred.
                update(shared, [i](Shared& s) {
                    s.end_slot(i);
                    s.slots[i].pt = -1;
                    s.slots[i].send_ssrc = 0;
                });
                retired = true;
            }
        }
        if (retired) configure_remote(remote);
        pc->setRemoteDescription(std::move(remote));
    }
    std::string local(Type type, Milliseconds timeout) {
        pc->setLocalDescription(type);
        {
            std::unique_lock lock(shared->mutex);
            wait(*shared, lock, timeout, [&] { return shared->gathered; });
            if (shared->closed) throw std::logic_error("RTC closed while gathering");
        }
        auto sdp = pc->localDescription();
        if (!sdp || sdp->candidates().empty()) {
            update(shared, [](Shared& s) {
                s.fail(RtcFailure::no_local_candidate, "no local ICE candidate");
            });
            throw std::runtime_error("no local ICE candidate");
        }
        return std::string(*sdp);
    }
    void ready(size_t i, Milliseconds timeout) const {
        std::unique_lock lock(shared->mutex);
        auto& slot = shared->slots[i];
        wait(*shared, lock, timeout, [&] { return (slot.ready && !shared->restarting) || slot.ended; });
        if (shared->closed || slot.ended) throw std::logic_error("closed RTC channel or track");
    }
    std::optional<RtcMessage> receive(size_t i, Milliseconds timeout) {
        std::unique_lock lock(shared->mutex);
        auto& slot = shared->slots[i];
#ifdef MEILI_RTC_TEST_WAITS
        if (testing_detail::receive_waiting && !shared->closed && !slot.ended && slot.messages.empty()) {
            std::exchange(testing_detail::receive_waiting, nullptr)->count_down();
        }
#endif
        wait(*shared, lock, timeout, [&] { return slot.ended || !slot.messages.empty(); });
        if (slot.messages.empty()) return {};
        auto msg = std::move(slot.messages.front());
        slot.messages.pop_front();
        shared->flow(i).queued = slot.messages.size();
        return msg;
    }
    std::shared_ptr<rtc::Channel> writable(size_t i, bool buffering = false) {
        auto& slot = shared->slots[i];
        if (!shared->error.empty()) throw std::runtime_error(shared->error);
        if (shared->closed || (shared->restarting && !buffering) || slot.ended || !slot.ready || !slot.channel)
            throw std::logic_error("RTC channel or track is not open");
        return slot.channel;
    }

    // Caller holds sending but never the state lock while entering the backend.
    void transmit(size_t i, rtc::Channel& channel, RtcBytes packet) {
        auto& seq = sequences[i];
        const int input = std::to_integer<int>(packet[2]) * 256 + std::to_integer<int>(packet[3]);
        const auto offset = seq.resume ? static_cast<std::uint16_t>(*seq.last + 1 - input) : seq.offset;
        const auto output = static_cast<std::uint16_t>(input + offset);
        packet[2] = std::byte(output >> 8);
        packet[3] = std::byte(output);
        if (!channel.send(std::move(packet)))
            throw std::system_error(std::make_error_code(std::errc::network_unreachable));
        seq = {output, offset, false};
    }
};

RtcPeer::RtcPeer(std::string address) : RtcPeer(std::move(address), {}) {}
RtcPeer::RtcPeer(std::string address, RtcConfig config)
    : impl_(std::make_unique<Impl>(address, std::move(config))) {}
RtcPeer::~RtcPeer() { close(); }

void RtcPeer::add_data_channel(const std::string& label) {
    if (label.size() > 65535) throw std::invalid_argument("RTC label too long");
    std::lock_guard lock(impl_->signaling);
    impl_->require_phase(Impl::Phase::initial);
    if (impl_->channel_label) throw std::logic_error("one data channel per peer");
    attach(impl_->shared, data_slot, impl_->pc->createDataChannel(label));
    impl_->channel_label = label;
}
void RtcPeer::add_send_track(RtcMedia media, std::uint32_t ssrc) {
    if (!ssrc) throw std::invalid_argument("zero RTC SSRC");
    const size_t i = index(media);
    std::lock_guard lock(impl_->signaling);
    impl_->require_negotiation(impl_->offerer);
    for (size_t j = 1; j < impl_->sources.size(); ++j)
        if (((impl_->sources[j] || impl_->tracks[j]) &&
             std::string_view(codecs[j-1].type) == codecs[i-1].type) || impl_->sources[j] == ssrc)
            throw std::invalid_argument("duplicate RTC media kind or SSRC");
    impl_->sources[i] = ssrc;
}

std::string RtcPeer::offer(Milliseconds timeout) {
    check_timeout(timeout);
    std::lock_guard lock(impl_->signaling);
    impl_->require_negotiation(true);
    if (impl_->phase == Impl::Phase::established && impl_->sources == impl_->offered_sources)
        throw std::logic_error("RTC no new track to negotiate");
    impl_->phase = Impl::Phase::offering;
    impl_->offerer = true;
    impl_->offered_sources = impl_->sources;
    for (size_t i = 1; i < impl_->sources.size(); ++i) {
        if (!impl_->sources[i] || impl_->tracks[i]) continue;
        const auto codec = codecs[i-1];
        if (codec.kind == RtcMedia::opus_audio) {
            rtc::Description::Audio audio("audio", Direction::SendRecv);
            audio.addOpusCodec(codec.pt);
            audio.addExtMap({1, detail::mid_uri});
            impl_->add_track(i, std::move(audio), codec.pt, impl_->sources[i]);
        } else {
            rtc::Description::Video video("video", Direction::SendRecv);
            video.addExtMap({1, detail::mid_uri});
            if (codec.kind == RtcMedia::h264_video) video.addH264Codec(codec.pt);
            else video.addVP8Codec(codec.pt);
            impl_->add_track(i, std::move(video), codec.pt, impl_->sources[i]);
        }
    }
    return impl_->local(Type::Offer, timeout);
}

std::string RtcPeer::answer(const std::string& sdp, Milliseconds timeout) {
    check_timeout(timeout);
    std::lock_guard lock(impl_->signaling);
    impl_->require_negotiation(false);
    if (impl_->channel_label) throw std::logic_error("the offering peer creates the data channel");
    auto remote = impl_->parse_remote(sdp, Type::Offer);
    impl_->phase = Impl::Phase::answering;
    std::array<bool, codecs.size() + 1> active{}, stopped{};
    for (int line = 0; line < remote.mediaCount(); ++line) {
        auto entry = remote.media(line);
        auto* ptr = std::get_if<rtc::Description::Media*>(&entry);
        if (!ptr) continue;
        auto& offered = **ptr;
        // A stopped m-line retains its MID in the answer but needs no local track.
        // Another m-line of the same media kind may still carry live traffic.
        if (media_stopped(offered)) {
            for (size_t i = 1; i < stopped.size(); ++i)
                if (offered.type() == codecs[i-1].type) stopped[i] = true;
            continue;
        }
        bool matched = false;
        for (size_t i = 1; i < active.size() && !matched; ++i) {
            const auto& codec = codecs[i-1];
            if (codec.kind == RtcMedia::h264_video && impl_->sources[index(RtcMedia::vp8_video)]) continue;
            if (codec.kind == RtcMedia::vp8_video && impl_->sources[index(RtcMedia::h264_video)]) continue;
            for (int pt : offered.payloadTypes()) {
                if (!same_codec(offered, codec, pt)) continue;
                if (active[i] || (codec.kind != RtcMedia::opus_audio &&
                    (active[index(RtcMedia::vp8_video)] || active[index(RtcMedia::h264_video)])))
                    throw std::invalid_argument("duplicate RTC media section");
                if (impl_->tracks[i]) {
                    active[i] = matched = true;
                    break;
                }
                const auto dir = offered.direction();
                const bool transmit = impl_->sources[i] && dir != Direction::SendOnly;
                const bool receive = dir != Direction::RecvOnly;
                auto media = offered.reciprocate();
                media.clearSSRCs();
                for (int payload : offered.payloadTypes())
                    if (payload != pt) media.removeRtpMap(payload);
                Direction local_dir = receive ? Direction::RecvOnly : Direction::Inactive;
                if (transmit) local_dir = receive ? Direction::SendRecv : Direction::SendOnly;
                media.setDirection(local_dir);
                impl_->add_track(i, std::move(media), pt, transmit ? impl_->sources[i] : 0);
                if (local_dir == Direction::Inactive)
                    update(impl_->shared, [i](Shared& s) { s.end_slot(i); s.slots[i].pt = -1; });
                active[i] = matched = true;
                break;
            }
        }
        if (!matched) throw std::invalid_argument("unsupported RTC media section");
    }
    for (size_t i = 1; i < active.size(); ++i) {
        if (active[i]) continue;
        if (stopped[i]) update(impl_->shared, [i](Shared& s) { s.end_slot(i); });
        else if (impl_->sources[i]) throw std::invalid_argument("configured track missing from offer");
    }
    impl_->configure_remote(remote);
    impl_->pc->setRemoteDescription(std::move(remote));
    auto result = impl_->local(Type::Answer, timeout);
    impl_->phase = Impl::Phase::established;
    return result;
}

void RtcPeer::apply_answer(const std::string& sdp) {
    std::lock_guard lock(impl_->signaling);
    impl_->require_phase(Impl::Phase::offering);
    auto remote = impl_->parse_remote(sdp, Type::Answer);
    auto local = impl_->pc->localDescription();
    if (!local || remote.mediaCount() != local->mediaCount())
        throw std::invalid_argument("RTC answer differs from offered media sections");
    std::array<bool, codecs.size() + 1> stopped{}, no_sender{};
    for (int line = 0; line < remote.mediaCount(); ++line) {
        auto offered = local->media(line);
        auto accepted = remote.media(line);
        const auto* expected = std::visit([](auto* entry) -> rtc::Description::Entry* { return entry; }, offered);
        const auto* actual = std::visit([](auto* entry) -> rtc::Description::Entry* { return entry; }, accepted);
        if (actual->mid() != expected->mid() || actual->type() != expected->type())
            throw std::invalid_argument("RTC answer rejected or changed an offered media section");
        if (actual->type() == "application" && actual->isRemoved()) stopped[data_slot] = true;
        if (auto* media = std::get_if<rtc::Description::Media*>(&accepted)) {
            for (size_t i = 1; i < impl_->sources.size(); ++i) {
                const auto& codec = codecs[i-1];
                if (!impl_->sources[i] || actual->type() != codec.type) continue;
                stopped[i] = media_stopped(*actual);
                if (!stopped[i] && !same_codec(**media, codec, codec.pt))
                    throw std::invalid_argument("RTC answer rejected offered codec");
                no_sender[i] = stopped[i] || actual->direction() == Direction::SendOnly;
            }
        }
    }
    impl_->configure_remote(remote);
    {
        std::lock_guard state_lock(impl_->shared->mutex);
        for (size_t i = 0; i < stopped.size(); ++i) {
            auto& slot = impl_->shared->slots[i];
            if (no_sender[i]) slot.send_ssrc = 0;
            if (stopped[i]) {
                impl_->shared->end_slot(i);
                slot.pt = -1;
            }
        }
    }
    impl_->shared->changed.notify_all();
    impl_->pc->setRemoteDescription(std::move(remote));
    impl_->phase = Impl::Phase::established;
}

bool RtcPeer::supports_ice_restart() noexcept {
#ifdef RTC_HAS_ICE_RESTART
    return true;
#else
    return false;
#endif
}

RtcRestart RtcPeer::restart_offer(Milliseconds timeout, std::optional<std::string> address) {
    check_timeout(timeout);
    std::lock_guard lock(impl_->signaling);
    if (impl_->phase == Impl::Phase::restarting) {
        impl_->require_phase(Impl::Phase::restarting);
        return impl_->last_local;
    }
    impl_->require_phase(Impl::Phase::established);
    if (!impl_->offerer) throw std::logic_error("RTC restart requires the offerer");
    impl_->begin_restart(address);
    impl_->last_local = {impl_->last_local.generation + 1, impl_->local(Type::Offer, timeout)};
    impl_->phase = Impl::Phase::restarting;
    return impl_->last_local;
}

RtcRestart RtcPeer::answer_restart(const RtcRestart& offer, Milliseconds timeout,
                                   std::optional<std::string> address) {
    check_timeout(timeout);
    std::lock_guard lock(impl_->signaling);
    impl_->require_phase(Impl::Phase::established);
    if (impl_->offerer) throw std::logic_error("RTC restart requires the answerer");
    if (offer.generation && offer.generation == impl_->last_local.generation &&
        offer.sdp == impl_->last_remote) return impl_->last_local;
    if (offer.generation != impl_->last_local.generation + 1)
        throw std::invalid_argument("unexpected RTC restart generation");
    auto remote = impl_->parse_remote(offer.sdp, Type::Offer, true);
    impl_->begin_restart(address);
    impl_->apply_restart(std::move(remote));
    impl_->last_local = {offer.generation, impl_->local(Type::Answer, timeout)};
    impl_->last_remote = offer.sdp;
    return impl_->last_local;
}

void RtcPeer::apply_restart_answer(const RtcRestart& answer) {
    std::lock_guard lock(impl_->signaling);
    impl_->require_phase(Impl::Phase::restarting);
    if (answer.generation != impl_->last_local.generation)
        throw std::invalid_argument("stale RTC restart answer");
    impl_->apply_restart(impl_->parse_remote(answer.sdp, Type::Answer, true));
    impl_->phase = Impl::Phase::established;
}

void RtcPeer::wait_connected(Milliseconds timeout) {
    auto& s = *impl_->shared;
    std::unique_lock lock(s.mutex);
    wait(s, lock, timeout, [&] {
        return s.established() || (s.expects_data && s.slots[data_slot].ended);
    });
    if (!s.established()) throw std::logic_error("RTC peer or data channel closed while connecting");
}
std::unique_ptr<RtcPeer> RtcPeer::reconnect(std::optional<std::string> address,
                                            std::optional<RtcConfig> config) {
    std::scoped_lock lock(impl_->signaling, impl_->sending);
    auto next = std::make_unique<RtcPeer>(address.value_or(impl_->bound_address),
                                          config ? std::move(*config) : impl_->options);
    if (impl_->channel_label) next->add_data_channel(*impl_->channel_label);
    for (size_t i = 1; i < impl_->sources.size(); ++i) {
        if (!impl_->sources[i]) continue;
        next->add_send_track(codecs[i - 1].kind, impl_->sources[i]);
        const auto last = impl_->sequences[i].last;
        next->impl_->sequences[i] = {last, 0, last.has_value()};
    }
    close();
    return next;
}

void RtcPeer::wait_data_channel(Milliseconds timeout) { impl_->ready(data_slot, timeout); }
void RtcPeer::wait_track(RtcMedia media, Milliseconds timeout) { impl_->ready(index(media), timeout); }

void RtcPeer::send(const RtcMessage& message) {
    const auto size = std::visit([](const auto& v) { return v.size(); }, message);
    if (size > max_message) throw std::length_error("RTC message exceeds 64 KiB");
    std::lock_guard send_lock(impl_->sending);
    std::shared_ptr<rtc::Channel> ch;
    {
        std::lock_guard lock(impl_->shared->mutex);
        ch = impl_->writable(data_slot);
    }
    if (size > ch->maxMessageSize()) throw std::length_error("RTC message exceeds remote limit");
    const auto buffered = ch->bufferedAmount();
    const auto limit = impl_->options.send_buffer_bytes;
    if (buffered >= limit || size > limit - buffered) {
        std::lock_guard lock(impl_->shared->mutex);
        ++impl_->shared->counters.send_backpressure;
        throw std::system_error(std::make_error_code(std::errc::no_buffer_space));
    }
    std::visit([&](const auto& payload) { ch->send(payload); }, message);
    impl_->sent(data_slot, size);
}
std::optional<RtcMessage> RtcPeer::receive(Milliseconds timeout) {
    return impl_->receive(data_slot, timeout);
}

int RtcPeer::payload_type(RtcMedia media) const {
    std::lock_guard lock(impl_->shared->mutex);
    int pt = impl_->shared->slots[index(media)].pt;
    if (pt < 0) throw std::logic_error("RTC track not negotiated");
    return pt;
}
void RtcPeer::send_rtp(RtcMedia media, const RtcBytes& packet) {
    std::lock_guard send_lock(impl_->sending);
    const auto i = index(media);
    std::shared_ptr<rtc::Channel> ch;
    {
        std::lock_guard lock(impl_->shared->mutex);
        auto& buffer = impl_->shared->audio_buffer;
        const bool buffering = media == RtcMedia::opus_audio && buffer.stats().active;
        ch = impl_->writable(i, buffering);
        const auto& slot = impl_->shared->slots[i];
        if (!slot.send_ssrc) throw std::logic_error("RTC track has no local sender");
        const auto view = parse_rtp(packet);
        if (view.payload_type != slot.pt || view.ssrc != slot.send_ssrc)
            throw std::invalid_argument("RTP payload type or SSRC differs from negotiated sender");
        if (packet.size() > slot.max_packet) throw std::length_error("RTP packet exceeds MTU");
        if (buffering) {
            buffer.push(packet, detail::AudioBuffer::Clock::now());
            return;
        }
    }
    impl_->transmit(i, *ch, packet);
    impl_->sent(i, packet.size());
}

void RtcPeer::pause_audio(std::size_t max_packets, Milliseconds max_age) {
    std::lock_guard send_lock(impl_->sending);
    auto& s = *impl_->shared;
    std::lock_guard lock(s.mutex);
    const auto i = index(RtcMedia::opus_audio);
    impl_->writable(i);
    if (!s.established() || !s.slots[i].send_ssrc)
        throw std::logic_error("RTC audio pause requires a connected sender");
    s.audio_buffer.begin(max_packets, max_age);
}

void RtcPeer::resume_audio() {
    // No live packet can overtake the backlog. Close and channel callbacks
    // take only the state lock and can still invalidate the remaining queue.
    std::lock_guard send_lock(impl_->sending);
    auto& s = *impl_->shared;
    const auto i = index(RtcMedia::opus_audio);
    for (;;) {
        std::shared_ptr<rtc::Channel> ch;
        std::optional<RtcBytes> packet;
        {
            std::lock_guard lock(s.mutex);
            ch = impl_->writable(i);
            if (!s.established() || !s.audio_buffer.stats().active)
                throw std::logic_error("RTC audio resume requires a connected paused sender");
            packet = s.audio_buffer.take(detail::AudioBuffer::Clock::now());
            if (!packet) return;
        }
        const auto size = packet->size();
        try {
            impl_->transmit(i, *ch, std::move(*packet));
        } catch (...) {
            std::lock_guard lock(s.mutex);
            s.audio_buffer.complete(false);
            throw;
        }
        impl_->sent(i, size, true);
    }
}

void RtcPeer::cancel_audio_pause() {
    std::lock_guard send_lock(impl_->sending);
    std::lock_guard lock(impl_->shared->mutex);
    impl_->shared->audio_buffer.cancel();
}

std::optional<RtcBytes> RtcPeer::receive_rtp(RtcMedia media, Milliseconds timeout) {
    auto message = impl_->receive(index(media), timeout);
    if (!message) return {};
    return std::get<RtcBytes>(std::move(*message));
}
RtcStats RtcPeer::stats() const {
    // getSelectedCandidatePair reads the BUNDLE MID that setRemoteDescription
    // replaces. Skip path details while signaling instead of waiting on ICE.
    std::shared_lock signaling(impl_->signaling, std::try_to_lock);
    RtcStats result;
    std::shared_ptr<rtc::Channel> channel;
    {
        std::lock_guard lock(impl_->shared->mutex);
        result = impl_->shared->counters;
        result.audio_buffer = impl_->shared->audio_buffer.stats();
        result.closed = impl_->shared->closed;
        result.connected = impl_->shared->established();
        channel = impl_->shared->slots[data_slot].channel;
    }
    if (channel) result.buffered_bytes = channel->bufferedAmount();
    rtc::Candidate local, remote;
    if (signaling && result.connected && impl_->pc->getSelectedCandidatePair(&local, &remote)) {
        result.path_known = true;
        result.local_relay = local.type() == rtc::Candidate::Type::Relayed;
        // libjuice may return its first local host candidate for a direct pair.
        // The passive remote candidate identifies the selected TCP connection.
        const auto transport = remote.transportType();
        result.tcp = transport == rtc::Candidate::TransportType::TcpPassive ||
                     transport == rtc::Candidate::TransportType::TcpSo;
    }
    return result;
}
void RtcPeer::close() {
    // A callback may keep Shared alive after the peer is gone. Retire channel
    // handles here, outside both the state lock and the callback's own lock.
    std::array<std::shared_ptr<rtc::Channel>, codecs.size() + 1> retiring;
    {
        std::lock_guard lock(impl_->shared->mutex);
        impl_->shared->finish(RtcIceState::closed);
        for (size_t i = 0; i < retiring.size(); ++i)
            retiring[i] = std::move(impl_->shared->slots[i].channel);
    }
    impl_->shared->changed.notify_all();
    impl_->pc->close();
}
} // namespace meili::transport
