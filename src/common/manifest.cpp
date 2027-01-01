#include "common/manifest.h"

namespace rb {

nlohmann::json manifest_to_json(const SnapshotManifest& m) {
    nlohmann::json j;
    j["request_id"] = m.request_id;
    j["session_id"] = m.session_id;
    j["fps"] = m.fps;
    j["width"] = m.width;
    j["height"] = m.height;
    j["start_pts_90k"] = m.start_pts_90k;
    j["end_pts_90k"] = m.end_pts_90k;
    j["available_ms"] = m.available_ms;
    j["requested_ms"] = m.requested_ms;
    j["segments"] = nlohmann::json::array();
    for (const auto& s : m.segments) {
        j["segments"].push_back(nlohmann::json{{"path", s.path}, {"base_pts_90k", s.base_pts_90k}});
    }
    j["tracks"] = nlohmann::json::array();
    for (const auto& t : m.tracks) {
        j["tracks"].push_back(nlohmann::json{{"pid", t.pid}, {"name", t.name}, {"channels", t.channels}});
    }
    j["files"] = nlohmann::json::array();
    for (const auto& f : m.files) {
        j["files"].push_back(nlohmann::json{{"path", f.first}, {"reserved", f.second}});
    }
    j["snapshot_reserved"] = m.snapshot_reserved;
    return j;
}

bool manifest_from_json(const nlohmann::json& j, SnapshotManifest& m, std::string* error) {
    try {
        m = SnapshotManifest{};
        m.request_id = j.value("request_id", std::uint64_t{0});
        m.session_id = j.value("session_id", std::uint64_t{0});
        m.fps = j.value("fps", 60);
        m.width = j.value("width", 0);
        m.height = j.value("height", 0);
        m.start_pts_90k = j.value("start_pts_90k", std::int64_t{0});
        m.end_pts_90k = j.value("end_pts_90k", std::int64_t{0});
        m.available_ms = j.value("available_ms", 0.0);
        m.requested_ms = j.value("requested_ms", 0.0);
        for (const auto& s : j.value("segments", nlohmann::json::array())) {
            m.segments.push_back({s.value("path", std::string{}), s.value("base_pts_90k", std::int64_t{0})});
        }
        for (const auto& t : j.value("tracks", nlohmann::json::array())) {
            m.tracks.push_back({t.value("pid", 0), t.value("name", std::string{}), t.value("channels", 2)});
        }
        for (const auto& f : j.value("files", nlohmann::json::array())) {
            m.files.push_back({f.value("path", std::string{}), f.value("reserved", std::uint64_t{0})});
        }
        m.snapshot_reserved = j.value("snapshot_reserved", std::int64_t{0});
        return true;
    } catch (const std::exception& e) {
        if (error) *error = e.what();
        return false;
    }
}

} // namespace rb
