#pragma once

#include <cstddef>
#include <stdexcept>
#include <string_view>

namespace meili::transport::detail {

inline std::string_view check_media_line(std::string_view line) {
    // Three leading fields (media, port, protocol) followed by formats.
    // libdatachannel reads RTP payload types as integers. Require separate
    // decimal tokens so an integer sign cannot smuggle in another format.
    std::size_t fields = 0;
    std::string_view kind;
    while (true) {
        auto start = line.find_first_not_of(" \t");
        if (start == line.npos) break;
        line.remove_prefix(start);
        auto end = line.find_first_of(" \t");
        const auto field = line.substr(0, end);
        if (++fields > 3 + 128) throw std::length_error("RTC SDP media formats");
        if (fields == 1) kind = field;
        if (field.find_first_of("\f\v") != field.npos ||
            ((fields == 2 || (fields > 3 && kind != "application")) &&
             field.find_first_not_of("0123456789") != field.npos))
            throw std::invalid_argument("invalid RTC SDP media field");
        line.remove_prefix(field.size());
    }
    if (fields < 4) throw std::invalid_argument("incomplete RTC SDP media line");
    return kind;
}

// Count the original fields, before the SDP parser allocates or deduplicates them.
inline void check_remote_sdp(std::string_view sdp) {
    if (sdp.size() > 128 * 1024) throw std::length_error("RTC SDP size");
    if (sdp.find('\0') != sdp.npos) throw std::invalid_argument("RTC SDP contains NUL");

    std::size_t sections = 0, attributes = 0, candidates = 0;
    bool data_seen = false;
    while (!sdp.empty()) {
        auto end = sdp.find('\n');
        auto line = sdp.substr(0, end);
        sdp.remove_prefix(end == sdp.npos ? sdp.size() : end + 1);
        if (line.ends_with('\r')) line.remove_suffix(1);
        if (line.find('\r') != line.npos) throw std::invalid_argument("RTC SDP line ending");
        if (line.starts_with("m=")) {
            if (++sections > 16) throw std::length_error("RTC SDP media sections");
            attributes = 0;
            // libdatachannel replaces an earlier application section while
            // parsing. Reject duplicates before the first MID disappears.
            if (check_media_line(line.substr(2)) == "application") {
                if (data_seen) throw std::invalid_argument("multiple RTC data sections");
                data_seen = true;
            }
        } else if (line.starts_with("a=")) {
            if (++attributes > 256) throw std::length_error("RTC SDP attributes");
            if (line.starts_with("a=candidate:") && ++candidates > 20)
                throw std::length_error("RTC SDP ICE candidates");
        }
    }
}
} // namespace meili::transport::detail
