// MZ_READ_LE16/32 used to cast the byte pointer to mz_uint16*/mz_uint32* on x86.
// mz_zip_reader_locate_header_sig walks every byte offset, so those loads were
// misaligned (UB; UBSan aborts 3MF import). BambuStudio #13698.
#include <catch2/catch.hpp>

#include "libslic3r/miniz_extension.hpp"

#include <string>

using namespace Slic3r;

TEST_CASE("MZ_READ_LE16 and MZ_READ_LE32 return little-endian values at every byte offset", "[miniz]")
{
    // 8 bytes so a 4-byte read at offset 3 stays in bounds. alignas(4) keeps the
    // base aligned; the +1/+2/+3 cases are the ones that used to be UB on x86.
    alignas(4) const unsigned char buf[8] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};

    REQUIRE(MZ_READ_LE16(buf + 0) == 0x2211);
    REQUIRE(MZ_READ_LE16(buf + 1) == 0x3322);
    REQUIRE(MZ_READ_LE16(buf + 2) == 0x4433);
    REQUIRE(MZ_READ_LE16(buf + 3) == 0x5544);

    REQUIRE(MZ_READ_LE32(buf + 0) == 0x44332211u);
    REQUIRE(MZ_READ_LE32(buf + 1) == 0x55443322u);
    REQUIRE(MZ_READ_LE32(buf + 2) == 0x66554433u);
    REQUIRE(MZ_READ_LE32(buf + 3) == 0x77665544u);
}

TEST_CASE("ZIP reader lists a heap archive after a byte-by-byte central directory scan", "[miniz]")
{
    mz_zip_archive writer;
    mz_zip_zero_struct(&writer);
    REQUIRE(mz_zip_writer_init_heap(&writer, 0, 0));
    const char payload[] = "hello";
    REQUIRE(mz_zip_writer_add_mem(&writer, "a.txt", payload, 5, MZ_NO_COMPRESSION));
    void  *buf  = nullptr;
    size_t size = 0;
    REQUIRE(mz_zip_writer_finalize_heap_archive(&writer, &buf, &size));
    mz_zip_writer_end(&writer);
    REQUIRE(buf != nullptr);

    mz_zip_archive reader;
    mz_zip_zero_struct(&reader);
    REQUIRE(mz_zip_reader_init_mem(&reader, buf, size, 0));
    REQUIRE(mz_zip_reader_get_num_files(&reader) == 1);
    mz_zip_archive_file_stat st;
    REQUIRE(mz_zip_reader_file_stat(&reader, 0, &st));
    REQUIRE(std::string(st.m_filename) == "a.txt");
    mz_zip_reader_end(&reader);
    mz_free(buf);
}

TEST_CASE("ZIP reader opens the umlaut 3MF that UBSan used to abort on", "[miniz]")
{
    const std::string path = std::string(TEST_DATA_DIR) + "/test_3mf/Geräte/Büchse.3mf";
    mz_zip_archive    zip;
    mz_zip_zero_struct(&zip);
    REQUIRE(open_zip_reader(&zip, path));
    REQUIRE(mz_zip_reader_get_num_files(&zip) == 5);
    close_zip_reader(&zip);
}
