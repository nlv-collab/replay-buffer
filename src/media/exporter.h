#pragma once

#include "common/quota.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace rb {

struct ExportSegmentInfo {
    std::string path;
    std::int64_t base_pts_90k = 0; // master timeline at the segment's first IDR
};

struct ExportTrack {
    int pid = 0;
    std::string name;
    int channels = 2;
};

struct ExportInput {
    std::vector<ExportSegmentInfo> segments;
    std::vector<ExportTrack> tracks;
    int fps = 60;
    int width = 0; // 0 => from decoded frames
    int height = 0;
    bool cqp = false;
    int bitrate_kbps = 20000;
    int qp_i = 20;
    int qp_p = 22;
    std::string encoder = "auto";
};

struct ExportRange {
    std::int64_t start_pts_90k = 0; // inclusive, master timeline
    std::int64_t end_pts_90k = 0;   // exclusive
};

struct ExportOutput {
    std::uint64_t output_bytes = 0;
    std::int64_t video_frames = 0;
    std::int64_t audio_samples = 0;
    std::int64_t duration_ms = 0;
};

// Exact export of snapshot TS segments: decodes from the preceding IDR, keeps frames inside
// [start, end), re-encodes video with the hardware encoder and re-encodes every audio track
// with a continuous AAC encoder. Writes a seekable MP4 into the bounded .partial file via a
// custom AVIOContext. The caller validates and publishes the result.
bool export_exact_mp4(const ExportInput& input, const ExportRange& range, const std::filesystem::path& partial,
                      SharedQuota* quota, QuotaClass cls, std::uint64_t max_bytes, ExportOutput* out,
                      std::string* error);

} // namespace rb
