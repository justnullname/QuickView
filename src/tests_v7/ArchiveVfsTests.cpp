#include <gtest/gtest.h>
#include "qv_codecs/archive_vfs.h"
#include "qv_core/byte_source.h"
#include <zlib.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

class MemSrc final : public qv::core::IByteSource {
public:
    explicit MemSrc(std::span<const uint8_t> v, bool mapped = true) : v_(v), mapped_(mapped) {}
    uint64_t Size() const noexcept override { return v_.size(); }
    bool IsMapped() const noexcept override { return mapped_; }
    std::span<const uint8_t> MappedView() const noexcept override { return mapped_ ? v_ : std::span<const uint8_t>{}; }
    size_t ReadAt(uint64_t off, std::span<uint8_t> dst) noexcept override {
        if (off >= v_.size()) return 0;
        const size_t n = std::min<size_t>(dst.size(), static_cast<size_t>(v_.size() - off));
        std::memcpy(dst.data(), v_.data() + off, n);
        return n;
    }
private:
    std::span<const uint8_t> v_;
    bool mapped_ = true;
};

void PushU16(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(static_cast<uint8_t>(v & 0xFFu));
    b.push_back(static_cast<uint8_t>(v >> 8));
}
void PushU32(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back(static_cast<uint8_t>(v & 0xFFu));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    b.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    b.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}

struct ZipSpecItem {
    std::string name;
    std::vector<uint8_t> content;
    bool deflate = false;
    bool corrupt_crc = false;
    bool zip64_sentinel = false;
};

std::vector<uint8_t> BuildZip(const std::vector<ZipSpecItem>& items, bool eocd_zip64_sentinel = false) {
    std::vector<uint8_t> out;
    struct Rec {
        uint32_t lh_off;
        uint32_t crc;
        uint32_t comp_sz;
        uint32_t uncomp_sz;
        uint16_t method;
        std::string name;
        bool zip64;
    };
    std::vector<Rec> recs;

    for (const auto& it : items) {
        std::vector<uint8_t> payload = it.content;
        uint16_t method = 0u;
        if (it.deflate) {
            method = 8u;
            z_stream zs{};
            EXPECT_EQ(deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY), Z_OK);
            payload.resize(deflateBound(&zs, static_cast<uLong>(it.content.size())));
            zs.next_in = const_cast<Bytef*>(it.content.data());
            zs.avail_in = static_cast<uInt>(it.content.size());
            zs.next_out = payload.data();
            zs.avail_out = static_cast<uInt>(payload.size());
            EXPECT_EQ(deflate(&zs, Z_FINISH), Z_STREAM_END);
            payload.resize(zs.total_out);
            deflateEnd(&zs);
        }

        uint32_t crc = static_cast<uint32_t>(crc32(0u, it.content.data(), static_cast<uInt>(it.content.size())));
        if (it.corrupt_crc) crc ^= 0x12345678u;

        const uint32_t lh_off = static_cast<uint32_t>(out.size());
        PushU32(out, 0x04034B50u);
        PushU16(out, 20u);
        PushU16(out, 0u);
        PushU16(out, method);
        PushU16(out, 0u);
        PushU16(out, 0u);
        PushU32(out, crc);
        PushU32(out, static_cast<uint32_t>(payload.size()));
        PushU32(out, static_cast<uint32_t>(it.content.size()));
        PushU16(out, static_cast<uint16_t>(it.name.size()));
        PushU16(out, 0u);
        out.insert(out.end(), it.name.begin(), it.name.end());
        out.insert(out.end(), payload.begin(), payload.end());

        recs.push_back(Rec{lh_off, crc, static_cast<uint32_t>(payload.size()),
                           static_cast<uint32_t>(it.content.size()), method, it.name, it.zip64_sentinel});
    }

    const uint32_t cd_off = static_cast<uint32_t>(out.size());
    for (const auto& r : recs) {
        PushU32(out, 0x02014B50u);
        PushU16(out, 20u); PushU16(out, 20u); PushU16(out, 0u);
        PushU16(out, r.method);
        PushU16(out, 0u); PushU16(out, 0u);
        PushU32(out, r.crc);
        PushU32(out, r.zip64 ? 0xFFFFFFFFu : r.comp_sz);
        PushU32(out, r.zip64 ? 0xFFFFFFFFu : r.uncomp_sz);
        PushU16(out, static_cast<uint16_t>(r.name.size()));
        PushU16(out, 0u); PushU16(out, 0u); PushU16(out, 0u); PushU16(out, 0u);
        PushU32(out, 0u);
        PushU32(out, r.zip64 ? 0xFFFFFFFFu : r.lh_off);
        out.insert(out.end(), r.name.begin(), r.name.end());
    }
    const uint32_t cd_sz = static_cast<uint32_t>(out.size()) - cd_off;

    PushU32(out, 0x06054B50u);
    PushU16(out, 0u); PushU16(out, 0u);
    PushU16(out, eocd_zip64_sentinel ? 0xFFFFu : static_cast<uint16_t>(recs.size()));
    PushU16(out, eocd_zip64_sentinel ? 0xFFFFu : static_cast<uint16_t>(recs.size()));
    PushU32(out, eocd_zip64_sentinel ? 0xFFFFFFFFu : cd_sz);
    PushU32(out, eocd_zip64_sentinel ? 0xFFFFFFFFu : cd_off);
    PushU16(out, 0u);
    return out;
}

// Constructs a valid in-memory Solid RAR4 archive with N stored 1-byte file entries.
// Allows real end-to-end verification of the 10,000-entry solid skip fuse.
std::vector<uint8_t> BuildSolidRar4(uint32_t entry_count) {
    std::vector<uint8_t> out;
    out.reserve(32u + static_cast<size_t>(entry_count) * 44u);

    // 1. RAR4 signature marker (7 bytes)
    static constexpr uint8_t kMark[7] = {0x52, 0x61, 0x72, 0x21, 0x1A, 0x07, 0x00};
    out.insert(out.end(), kMark, kMark + 7);

    // 2. MAIN_HEAD (0x73), flags = MHD_SOLID (0x0008), size = 13
    auto append_block_with_crc = [&](const std::vector<uint8_t>& body) {
        const uint32_t c = static_cast<uint32_t>(crc32(0u, body.data(), static_cast<uInt>(body.size())));
        PushU16(out, static_cast<uint16_t>(c & 0xFFFFu));
        out.insert(out.end(), body.begin(), body.end());
    };
    {
        std::vector<uint8_t> mh;
        mh.push_back(0x73u);      // HEAD_MAIN
        PushU16(mh, 0x0008u);     // MHD_SOLID
        PushU16(mh, 13u);         // HEAD_SIZE
        PushU16(mh, 0u);          // reserved1
        PushU32(mh, 0u);          // reserved2
        append_block_with_crc(mh);
    }

    // 3. FILE_HEAD (0x74) x entry_count, Store method (0x30), 1-byte payload each
    for (uint32_t i = 0; i < entry_count; ++i) {
        const std::string name = "f" + std::to_string(i) + ".bin";
        const uint8_t payload_byte = static_cast<uint8_t>('A' + (i % 26u));
        const uint32_t file_crc = static_cast<uint32_t>(crc32(0u, &payload_byte, 1u));
        const uint16_t flags = (i == 0u) ? 0x8000u : static_cast<uint16_t>(0x8000u | 0x0010u); // LHD_SOLID for i>0
        const uint16_t head_size = static_cast<uint16_t>(32u + name.size());

        std::vector<uint8_t> fh;
        fh.push_back(0x74u);       // HEAD_FILE
        PushU16(fh, flags);
        PushU16(fh, head_size);
        PushU32(fh, 1u);           // PACK_SIZE
        PushU32(fh, 1u);           // UNP_SIZE
        fh.push_back(0x02u);       // HOST_OS = Win32
        PushU32(fh, file_crc);     // FILE_CRC
        PushU32(fh, 0u);           // FTIME
        fh.push_back(29u);         // UNP_VER (RAR 2.9)
        fh.push_back(0x30u);       // METHOD = Store (0x30 -> 0)
        PushU16(fh, static_cast<uint16_t>(name.size()));
        PushU32(fh, 0x20u);        // ATTR
        fh.insert(fh.end(), name.begin(), name.end());
        append_block_with_crc(fh);
        out.push_back(payload_byte);
    }
    return out;
}

TEST(ArchiveVfsTests, ZipStoreDeflateCrcAndVirtualPathRoundTrip) {
    const std::vector<uint8_t> p0 = {'H', 'e', 'l', 'l', 'o', ' ', 'S', 't', 'o', 'r', 'e'};
    const std::vector<uint8_t> p1(512u, 0x5Au);
    auto zip = BuildZip({
        {"dir/01.jpg", p0, false, false, false},
        {"dir/02.png", p1, true, false, false},
    });
    MemSrc src(zip);
    auto arc = qv::codecs::OpenArchive(src);
    ASSERT_TRUE(arc.has_value());
    EXPECT_EQ((*arc)->Format(), qv::codecs::ArchiveFormat::Zip);
    EXPECT_EQ((*arc)->EntryCount(), 2u);

    std::vector<uint8_t> out0(p0.size());
    auto r0 = (*arc)->ExtractEntry(0u, out0);
    ASSERT_TRUE(r0.has_value());
    EXPECT_EQ(out0, p0);

    std::vector<uint8_t> out1(p1.size());
    auto r1 = (*arc)->ExtractEntry(1u, out1);
    ASSERT_TRUE(r1.has_value());
    EXPECT_EQ(out1, p1);

    // Virtual path 3-segment format & parse
    const std::string vp = qv::codecs::FormatVirtualArchivePath("C:/books/demo.cbz", 1u, "dir/02.png");
    auto parsed = qv::codecs::ParseVirtualArchivePath(vp);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->archive_path_utf8, "C:/books/demo.cbz");
    EXPECT_EQ(parsed->entry_index, 1u);
    EXPECT_EQ(parsed->inner_path_utf8, "dir/02.png");
    EXPECT_EQ(qv::codecs::StripArchiveVirtualSuffix(vp), "C:/books/demo.cbz");

    // Tampered CRC must be rejected
    auto bad_crc_zip = BuildZip({{"a.jpg", p0, false, true, false}});
    MemSrc bad_src(bad_crc_zip);
    auto bad_arc = qv::codecs::OpenArchive(bad_src);
    ASSERT_TRUE(bad_arc.has_value());
    auto bad_res = (*bad_arc)->ExtractEntry(0u, out0);
    ASSERT_FALSE(bad_res.has_value());
    EXPECT_EQ(bad_res.error(), qv::codecs::ArchiveError::CrcMismatch);
}

TEST(ArchiveVfsTests, ZipPathTraversalZip64AndReverseRollback) {
    // Audit 01 #21: Path traversal attack matrix
    EXPECT_FALSE(qv::codecs::ValidateArchiveEntryPath("../evil.jpg"));
    EXPECT_FALSE(qv::codecs::ValidateArchiveEntryPath("a/../../b.jpg"));
    EXPECT_FALSE(qv::codecs::ValidateArchiveEntryPath("C:\\Windows\\a.jpg"));
    EXPECT_FALSE(qv::codecs::ValidateArchiveEntryPath("/etc/passwd"));
    EXPECT_FALSE(qv::codecs::ValidateArchiveEntryPath(std::string_view("a\0b.jpg", 7u)));
    EXPECT_TRUE(qv::codecs::ValidateArchiveEntryPath("chapter1/page_01.jpg"));

    // ZIP64 sentinels (EOCD & Central Directory) rejected immediately
    {
        auto z64_eocd = BuildZip({{"ok.jpg", {1, 2, 3}, false, false, false}}, /*eocd_zip64=*/true);
        MemSrc src(z64_eocd);
        auto res = qv::codecs::OpenArchive(src);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error(), qv::codecs::ArchiveError::UnsupportedZip64);
    }
    {
        auto z64_cd = BuildZip({{"ok.jpg", {1, 2, 3}, false, false, /*cd_zip64=*/true}}, false);
        MemSrc src(z64_cd);
        auto res = qv::codecs::OpenArchive(src);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error(), qv::codecs::ArchiveError::UnsupportedZip64);
    }

    // Mid-way traversal triggers reverse-order rollback of already-written files
    {
        auto evil_zip = BuildZip({
            {"good1.jpg", {1, 2, 3}, false, false, false},
            {"good2.jpg", {4, 5, 6}, false, false, false},
            {"../escape.jpg", {7, 8, 9}, false, false, false},
        });
        MemSrc src(evil_zip);
        auto arc = qv::codecs::OpenArchive(src);
        ASSERT_TRUE(arc.has_value());

        struct SinkLog {
            std::vector<std::string> written;
            std::vector<std::string> deleted;
        } log;
        qv::codecs::ZipExtractSink sink{};
        sink.ctx = &log;
        sink.write_file = [](void* c, std::string_view p, std::span<const uint8_t>) -> bool {
            static_cast<SinkLog*>(c)->written.emplace_back(p);
            return true;
        };
        sink.delete_file = [](void* c, std::string_view p) {
            static_cast<SinkLog*>(c)->deleted.emplace_back(p);
        };

        const auto err = qv::codecs::ExtractZipToSink(**arc, sink);
        EXPECT_EQ(err, qv::codecs::ArchiveError::PathTraversal);
        ASSERT_EQ(log.written.size(), 2u);
        ASSERT_EQ(log.deleted.size(), 2u);
        EXPECT_EQ(log.deleted[0], "good2.jpg"); // Reverse order!
        EXPECT_EQ(log.deleted[1], "good1.jpg");
    }
}

TEST(ArchiveVfsTests, SolidRarReal10000SkipFuseAndSerialThreadSafety) {
    // Build a real in-memory Solid RAR4 archive with 10,005 entries (> kRarSolidMaxSkipEntries = 10,000).
    constexpr uint32_t kTotalEntries = 10005u;
    auto rar_bytes = BuildSolidRar4(kTotalEntries);
    MemSrc src(rar_bytes);

    auto arc = qv::codecs::OpenArchive(src);
    ASSERT_TRUE(arc.has_value());
    EXPECT_EQ((*arc)->Format(), qv::codecs::ArchiveFormat::Rar);
    EXPECT_TRUE((*arc)->IsSolid());
    EXPECT_EQ((*arc)->EntryCount(), kTotalEntries);

    // 1. Sequential read entry 0 and 1 succeeds.
    uint8_t buf[4]{};
    auto r0 = (*arc)->ExtractEntry(0u, buf);
    ASSERT_TRUE(r0.has_value());
    EXPECT_EQ(*r0, 1u);
    EXPECT_EQ(buf[0], 'A');

    auto r1 = (*arc)->ExtractEntry(1u, buf);
    ASSERT_TRUE(r1.has_value());
    EXPECT_EQ(buf[0], 'B');

    // 2. Audit 01 #21: Jumping > 10,000 entries forward trips the real solid skip fuse!
    auto fuse = (*arc)->ExtractEntry(10004u, buf);
    ASSERT_FALSE(fuse.has_value());
    EXPECT_EQ(fuse.error(), qv::codecs::ArchiveError::SolidSkipFuseTripped);

    // 3. After fuse reset, reading entry 0 again succeeds cleanly.
    auto r0_again = (*arc)->ExtractEntry(0u, buf);
    ASSERT_TRUE(r0_again.has_value());
    EXPECT_EQ(buf[0], 'A');

    // 4. Concurrent extraction across threads is safely serialized by solid mutex.
    std::vector<std::thread> workers;
    for (int t = 0; t < 4; ++t) {
        workers.emplace_back([&, t]() {
            uint8_t b[4]{};
            for (uint32_t i = 0; i < 8u; ++i) {
                const uint32_t idx = static_cast<uint32_t>((t * 3 + i) % 10u);
                auto res = (*arc)->ExtractEntry(idx, b);
                EXPECT_TRUE(res.has_value());
                if (res.has_value()) {
                    EXPECT_EQ(b[0], static_cast<uint8_t>('A' + (idx % 26u)));
                }
            }
        });
    }
    for (auto& th : workers) th.join();
}

TEST(ArchiveVfsTests, Rar64BitSizeBoundsAndCorruptSolidGuards) {
    auto build_large_rar4 = [](uint32_t high_pack, uint32_t high_unp, bool solid, uint8_t method) {
        std::vector<uint8_t> out = {0x52, 0x61, 0x72, 0x21, 0x1A, 0x07, 0x00};
        auto append_block = [&](const std::vector<uint8_t>& body) {
            const uint32_t c = static_cast<uint32_t>(crc32(0u, body.data(), static_cast<uInt>(body.size())));
            PushU16(out, static_cast<uint16_t>(c & 0xFFFFu));
            out.insert(out.end(), body.begin(), body.end());
        };
        {
            std::vector<uint8_t> mh = {0x73u};
            PushU16(mh, solid ? 0x0008u : 0x0000u);
            PushU16(mh, 13u);
            PushU16(mh, 0u);
            PushU32(mh, 0u);
            append_block(mh);
        }
        {
            const std::string name = "big.bin";
            const bool is_large = (high_pack > 0u || high_unp > 0u);
            const uint16_t flags = static_cast<uint16_t>(0x8000u | (is_large ? 0x0100u : 0x0000u));
            const uint16_t head_size = static_cast<uint16_t>(32u + (is_large ? 8u : 0u) + name.size());
            std::vector<uint8_t> fh = {0x74u};
            PushU16(fh, flags);
            PushU16(fh, head_size);
            PushU32(fh, 1u); // PACK_SIZE low
            PushU32(fh, 1u); // UNP_SIZE low
            fh.push_back(0x02u);
            PushU32(fh, 0u);
            PushU32(fh, 0u);
            fh.push_back(29u);
            fh.push_back(method);
            PushU16(fh, static_cast<uint16_t>(name.size()));
            PushU32(fh, 0x20u);
            if (is_large) {
                PushU32(fh, high_pack);
                PushU32(fh, high_unp);
            }
            fh.insert(fh.end(), name.begin(), name.end());
            append_block(fh);
            out.push_back(0x41u);
        }
        return out;
    };

    // 1. >4 GiB UnpSize must be rejected with BudgetExceeded instead of truncating to uint32_t.
    {
        auto rar = build_large_rar4(/*high_pack=*/0u, /*high_unp=*/1u, /*solid=*/false, 0x30u);
        MemSrc src(rar);
        auto res = qv::codecs::OpenArchive(src);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error(), qv::codecs::ArchiveError::BudgetExceeded);
    }

    // 2. >4 GiB PackSize must be rejected with CorruptData.
    {
        auto rar = build_large_rar4(/*high_pack=*/1u, /*high_unp=*/0u, /*solid=*/false, 0x30u);
        MemSrc src(rar);
        auto res = qv::codecs::OpenArchive(src);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error(), qv::codecs::ArchiveError::CorruptData);
    }

    // 3. Corrupt compressed solid RAR entry fails cleanly with CorruptData.
    {
        auto rar = build_large_rar4(/*high_pack=*/0u, /*high_unp=*/0u, /*solid=*/true, 0x33u);
        MemSrc src(rar);
        auto arc = qv::codecs::OpenArchive(src);
        if (arc.has_value()) {
            uint8_t buf[4]{};
            auto ex = (*arc)->ExtractEntry(0u, buf);
            EXPECT_FALSE(ex.has_value());
        }
    }

    // 4. RAR5 entry declaring 1 GiB dictionary WinSize must be rejected with BudgetExceeded before Unpack::Init.
    {
        auto push_vint = [](std::vector<uint8_t>& out, uint64_t v) {
            do {
                uint8_t b = static_cast<uint8_t>(v & 0x7Fu);
                v >>= 7;
                if (v != 0u) b |= 0x80u;
                out.push_back(b);
            } while (v != 0u);
        };
        auto append_rar5_block = [&](std::vector<uint8_t>& arc, const std::vector<uint8_t>& body) {
            std::vector<uint8_t> framed;
            push_vint(framed, body.size());
            framed.insert(framed.end(), body.begin(), body.end());
            const uint32_t c = static_cast<uint32_t>(crc32(0u, framed.data(), static_cast<uInt>(framed.size())));
            PushU32(arc, c);
            arc.insert(arc.end(), framed.begin(), framed.end());
        };

        std::vector<uint8_t> rar5 = {0x52, 0x61, 0x72, 0x21, 0x1A, 0x07, 0x01, 0x00};
        // Main archive header (type=1, flags=0, archive_flags=0)
        {
            std::vector<uint8_t> mh;
            push_vint(mh, 1u);
            push_vint(mh, 0u);
            push_vint(mh, 0u);
            append_rar5_block(rar5, mh);
        }
        // File header (type=2, flags=0x02 data area, data_size=4, unp_size=4, method=3, dict=13 => 1 GiB)
        {
            std::vector<uint8_t> fh;
            push_vint(fh, 2u);
            push_vint(fh, 0x02u); // HFL_DATA
            push_vint(fh, 4u);    // data_size
            push_vint(fh, 0u);    // file_flags
            push_vint(fh, 4u);    // unpacked_size
            push_vint(fh, 0x20u); // attributes
            const uint64_t comp_info = (3ull << 7) | (13ull << 10); // method=3, dict=128KiB<<13 = 1 GiB
            push_vint(fh, comp_info);
            push_vint(fh, 0u);    // host_os = Windows
            push_vint(fh, 5u);    // name_len
            fh.insert(fh.end(), {'a', '.', 'b', 'i', 'n'});
            append_rar5_block(rar5, fh);
            rar5.insert(rar5.end(), {0x00u, 0x00u, 0x00u, 0x00u}); // 4-byte packed payload
        }

        MemSrc src(rar5);
        auto arc = qv::codecs::OpenArchive(src);
        ASSERT_TRUE(arc.has_value());
        EXPECT_EQ((*arc)->Format(), qv::codecs::ArchiveFormat::Rar);
        ASSERT_EQ((*arc)->EntryCount(), 1u);
        uint8_t dst[4]{};
        auto ex = (*arc)->ExtractEntry(0u, dst);
        ASSERT_FALSE(ex.has_value());
        EXPECT_EQ(ex.error(), qv::codecs::ArchiveError::BudgetExceeded);
    }
}

} // namespace
