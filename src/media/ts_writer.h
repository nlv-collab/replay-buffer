#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace rb {

class BoundedFile;

// Offset added to all PTS/DTS values inside a segment so that an AAC packet starting slightly
// before the segment's IDR still has a non-negative timestamp.
constexpr std::int64_t kTsPtsOffset90k = 180000;

// Minimal MPEG-TS muxer for the replay ring: one H.264 stream (Annex B) and 0..2 AAC-LC ADTS
// streams. Each segment is self-contained: PAT, PMT, SPS/PPS + IDR at the start. All PTS values
// are relative to the segment and already include kTsPtsOffset90k.
class TsWriter {
public:
    bool begin(BoundedFile* file, const std::vector<int>& audio_pids, std::string* error);
    bool write_video(const std::uint8_t* annexb, std::size_t size, std::int64_t pts_90k, bool idr,
                     std::string* error);
    bool write_audio(int pid, const std::uint8_t* raw_aac, std::size_t size, int channels,
                     std::int64_t pts_90k, std::string* error);
    // Writes only PSI tables again (optional periodic PAT/PMT refresh).
    bool write_tables(std::string* error);
    void reset();

    static constexpr int kVideoPid = 0x100;
    static constexpr int kPmtPid = 0x1000;

private:
    bool write_section_packets(int pid, const std::vector<std::uint8_t>& section, std::string* error);
    bool write_pes(int pid, const std::uint8_t* pes, std::size_t size, bool pcr, std::int64_t pcr_90k,
                   bool random_access, std::string* error);
    BoundedFile* file_ = nullptr;
    std::vector<int> audio_pids_;
    std::uint8_t cc_video_ = 0;
    std::uint8_t cc_audio_[2] = {0, 0};
    std::uint8_t cc_pat_ = 0;
    std::uint8_t cc_pmt_ = 0;
};

} // namespace rb
