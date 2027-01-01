#include "media/ts_writer.h"

#include "common/bounded_file.h"
#include "media/audio_encoder.h"

#include <algorithm>
#include <cstring>

namespace rb {

namespace {

std::uint32_t mpeg_crc32(const std::uint8_t* data, std::size_t size) {
    std::uint32_t crc = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < size; ++i) {
        crc ^= static_cast<std::uint32_t>(data[i]) << 24;
        for (int b = 0; b < 8; ++b) {
            crc = (crc & 0x80000000u) ? ((crc << 1) ^ 0x04C11DB7u) : (crc << 1);
        }
    }
    return crc;
}

void put_crc(std::vector<std::uint8_t>& section) {
    const std::uint32_t crc = mpeg_crc32(section.data(), section.size());
    section.push_back(static_cast<std::uint8_t>(crc >> 24));
    section.push_back(static_cast<std::uint8_t>(crc >> 16));
    section.push_back(static_cast<std::uint8_t>(crc >> 8));
    section.push_back(static_cast<std::uint8_t>(crc));
}

std::vector<std::uint8_t> build_pat() {
    std::vector<std::uint8_t> s = {0x00, 0xB0, 0x0D, 0x00, 0x01, 0xC1, 0x00, 0x00, 0x00, 0x01,
                                   static_cast<std::uint8_t>(0xE0 | ((TsWriter::kPmtPid >> 8) & 0x1F)),
                                   static_cast<std::uint8_t>(TsWriter::kPmtPid & 0xFF)};
    put_crc(s);
    return s;
}

std::vector<std::uint8_t> build_pmt(const std::vector<int>& audio_pids) {
    const int section_len = 13 + 5 * static_cast<int>(1 + audio_pids.size());
    std::vector<std::uint8_t> s = {0x02,
                                   static_cast<std::uint8_t>(0xB0 | ((section_len >> 8) & 0x0F)),
                                   static_cast<std::uint8_t>(section_len & 0xFF),
                                   0x00, 0x01, 0xC1, 0x00, 0x00,
                                   static_cast<std::uint8_t>(0xE0 | ((TsWriter::kVideoPid >> 8) & 0x1F)),
                                   static_cast<std::uint8_t>(TsWriter::kVideoPid & 0xFF),
                                   0xF0, 0x00,
                                   0x1B,
                                   static_cast<std::uint8_t>(0xE0 | ((TsWriter::kVideoPid >> 8) & 0x1F)),
                                   static_cast<std::uint8_t>(TsWriter::kVideoPid & 0xFF),
                                   0xF0, 0x00};
    for (int pid : audio_pids) {
        s.push_back(0x0F); // AAC ADTS
        s.push_back(static_cast<std::uint8_t>(0xE0 | ((pid >> 8) & 0x1F)));
        s.push_back(static_cast<std::uint8_t>(pid & 0xFF));
        s.push_back(0xF0);
        s.push_back(0x00);
    }
    put_crc(s);
    return s;
}

void put_pts(std::uint8_t* p, std::int64_t pts) {
    const std::uint64_t v = static_cast<std::uint64_t>(pts) & 0x1FFFFFFFFULL;
    p[0] = static_cast<std::uint8_t>(((v >> 29) & 0x0E) | 0x21);
    p[1] = static_cast<std::uint8_t>((v >> 22) & 0xFF);
    p[2] = static_cast<std::uint8_t>(((v >> 14) & 0xFE) | 0x01);
    p[3] = static_cast<std::uint8_t>((v >> 7) & 0xFF);
    p[4] = static_cast<std::uint8_t>(((v << 1) & 0xFE) | 0x01);
}

void put_pcr(std::uint8_t* p, std::int64_t pcr_90k) {
    const std::uint64_t base = static_cast<std::uint64_t>(pcr_90k) & 0x1FFFFFFFFULL;
    p[0] = static_cast<std::uint8_t>((base >> 25) & 0xFF);
    p[1] = static_cast<std::uint8_t>((base >> 17) & 0xFF);
    p[2] = static_cast<std::uint8_t>((base >> 9) & 0xFF);
    p[3] = static_cast<std::uint8_t>((base >> 1) & 0xFF);
    p[4] = static_cast<std::uint8_t>(((base & 1) << 7) | 0x7E);
    p[5] = 0x00;
}

} // namespace

void TsWriter::reset() {
    file_ = nullptr;
    audio_pids_.clear();
    cc_video_ = cc_pat_ = cc_pmt_ = 0;
    cc_audio_[0] = cc_audio_[1] = 0;
}

bool TsWriter::write_section_packets(int pid, const std::vector<std::uint8_t>& section, std::string* error) {
    std::uint8_t pkt[188];
    std::memset(pkt, 0xFF, sizeof(pkt));
    pkt[0] = 0x47;
    pkt[1] = static_cast<std::uint8_t>(0x40 | ((pid >> 8) & 0x1F));
    pkt[2] = static_cast<std::uint8_t>(pid & 0xFF);
    std::uint8_t& cc = (pid == 0) ? cc_pat_ : cc_pmt_;
    pkt[3] = static_cast<std::uint8_t>(0x10 | (cc & 0x0F));
    cc = static_cast<std::uint8_t>((cc + 1) & 0x0F);
    pkt[4] = 0x00; // pointer_field
    std::size_t pos = 5;
    const std::size_t n = std::min(section.size(), static_cast<std::size_t>(183));
    std::memcpy(pkt + pos, section.data(), n);
    return file_->write(pkt, sizeof(pkt), error);
}

bool TsWriter::begin(BoundedFile* file, const std::vector<int>& audio_pids, std::string* error) {
    reset();
    if (!file || audio_pids.size() > 2) {
        if (error) *error = "TsWriter::begin invalid arguments";
        return false;
    }
    file_ = file;
    audio_pids_ = audio_pids;
    return write_section_packets(0, build_pat(), error) && write_section_packets(kPmtPid, build_pmt(audio_pids_), error);
}

bool TsWriter::write_tables(std::string* error) {
    if (!file_) return false;
    return write_section_packets(0, build_pat(), error) && write_section_packets(kPmtPid, build_pmt(audio_pids_), error);
}

bool TsWriter::write_pes(int pid, const std::uint8_t* pes, std::size_t size, bool pcr, std::int64_t pcr_90k,
                         bool random_access, std::string* error) {
    std::size_t pos = 0;
    bool first = true;
    std::uint8_t* cc = &cc_video_;
    if (pid != kVideoPid) {
        for (std::size_t i = 0; i < audio_pids_.size(); ++i) {
            if (audio_pids_[i] == pid) cc = &cc_audio_[i];
        }
    }
    while (pos < size) {
        const std::size_t remaining = size - pos;
        const bool need_af = first && (pcr || random_access);
        const bool need_stuff = remaining < 184;
        int min_af = 0; // mandatory bytes in the adaptation field area after TL
        if (need_af) min_af = 1 + (pcr ? 6 : 0); // flags + PCR (if any)
        else if (need_stuff) min_af = 1;         // flags byte (zero) + stuffing
        int capacity = (min_af > 0) ? (183 - min_af) : 184;
        if (capacity < 1) capacity = 1;
        const int take = static_cast<int>(std::min<std::size_t>(remaining, static_cast<std::size_t>(capacity)));
        const int af_total = (need_af || need_stuff) ? (183 - take) : 0;
        std::uint8_t pkt[188];
        pkt[0] = 0x47;
        pkt[1] = static_cast<std::uint8_t>((first ? 0x40 : 0x00) | ((pid >> 8) & 0x1F));
        pkt[2] = static_cast<std::uint8_t>(pid & 0xFF);
        const int afc = af_total > 0 ? 3 : 1;
        pkt[3] = static_cast<std::uint8_t>((afc << 4) | (*cc & 0x0F));
        *cc = static_cast<std::uint8_t>((*cc + 1) & 0x0F);
        std::size_t off = 4;
        if (af_total > 0) {
            // adaptation_field_length counts every byte after this length byte: flags + PCR + stuffing.
            pkt[off++] = static_cast<std::uint8_t>(af_total);
            std::uint8_t flags = 0;
            if (pcr) flags |= 0x10;
            if (random_access) flags |= 0x40;
            pkt[off++] = flags; // if af_total >= 1
            if (pcr) {
                put_pcr(pkt + off, pcr_90k);
                off += 6;
            }
            while (off < 4 + 1 + static_cast<std::size_t>(af_total)) pkt[off++] = 0xFF;
        }
        std::memcpy(pkt + off, pes + pos, static_cast<std::size_t>(take));
        if (off + static_cast<std::size_t>(take) < 188) {
            // Should not happen: take is chosen so payload fills the packet, but keep a safe pad.
            std::memset(pkt + off + take, 0xFF, 188 - off - take);
        }
        if (!file_->write(pkt, sizeof(pkt), error)) return false;
        pos += static_cast<std::size_t>(take);
        first = false;
    }
    return true;
}

bool TsWriter::write_video(const std::uint8_t* annexb, std::size_t size, std::int64_t pts_90k, bool idr,
                           std::string* error) {
    if (!file_ || !annexb || size == 0) return false;
    std::vector<std::uint8_t> pes;
    pes.reserve(size + 32);
    pes.insert(pes.end(), {0x00, 0x00, 0x01, 0xE0, 0x00, 0x00, 0x80, 0x00, 0x00});
    // PES_packet_length = 0 is allowed for video; flags: PTS only, alignment for IDR.
    pes[7] = static_cast<std::uint8_t>(0x80 | (idr ? 0x04 : 0x00));
    pes[8] = 5;
    std::uint8_t pts[5];
    put_pts(pts, pts_90k);
    pes.insert(pes.end(), pts, pts + 5);
    pes.insert(pes.end(), annexb, annexb + size);
    return write_pes(kVideoPid, pes.data(), pes.size(), true, pts_90k, idr, error);
}

bool TsWriter::write_audio(int pid, const std::uint8_t* raw_aac, std::size_t size, int channels,
                           std::int64_t pts_90k, std::string* error) {
    if (!file_ || !raw_aac || size == 0) return false;
    bool known = false;
    for (int p : audio_pids_) known = known || (p == pid);
    if (!known) return false;
    std::uint8_t adts[7];
    make_adts_header(adts, size, channels);
    const std::size_t payload = 7 + size;
    const std::size_t pes_len = 3 + 5 + payload;
    std::vector<std::uint8_t> pes;
    pes.reserve(9 + payload);
    pes.push_back(0x00);
    pes.push_back(0x00);
    pes.push_back(0x01);
    pes.push_back(static_cast<std::uint8_t>(0xC0 | ((pid - 0x101) & 0x1F)));
    const std::size_t pl = pes_len <= 0xFFFF ? pes_len : 0;
    pes.push_back(static_cast<std::uint8_t>((pl >> 8) & 0xFF));
    pes.push_back(static_cast<std::uint8_t>(pl & 0xFF));
    pes.push_back(0x80);
    pes.push_back(0x84); // data_alignment_indicator + PTS only
    pes.push_back(0x05);
    std::uint8_t pts[5];
    put_pts(pts, pts_90k);
    pes.insert(pes.end(), pts, pts + 5);
    pes.insert(pes.end(), adts, adts + 7);
    pes.insert(pes.end(), raw_aac, raw_aac + size);
    return write_pes(pid, pes.data(), pes.size(), false, 0, false, error);
}

} // namespace rb
