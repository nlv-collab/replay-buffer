#pragma once

#include <nlohmann/json.hpp>

#include <cstdint>
#include <string>
#include <vector>

namespace rb {

// Snapshot manifest exchanged between the capture worker, the supervisor and the export worker.
// All *_pts_90k values are on the origin-relative master timeline.
struct ManifestSegment {
    std::string path;
    std::int64_t base_pts_90k = 0;
};

struct ManifestTrack {
    int pid = 0;
    std::string name;
    int channels = 2;
};

struct SnapshotManifest {
    std::uint64_t request_id = 0;
    std::uint64_t session_id = 0;
    int fps = 60;
    int width = 0;
    int height = 0;
    std::int64_t start_pts_90k = 0;
    std::int64_t end_pts_90k = 0;
    double available_ms = 0.0;
    double requested_ms = 0.0;
    std::vector<ManifestSegment> segments;
    std::vector<ManifestTrack> tracks;
    // Temporary snapshot files (path + allocation reserved in the shared ledger).
    std::vector<std::pair<std::string, std::uint64_t>> files;
    std::int64_t snapshot_reserved = 0;
};

nlohmann::json manifest_to_json(const SnapshotManifest& m);
bool manifest_from_json(const nlohmann::json& j, SnapshotManifest& m, std::string* error = nullptr);

} // namespace rb
