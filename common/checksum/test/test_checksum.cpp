#include <photon/common/checksum/crc32c.h>
#include <chrono>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include "../../../test/ci-tools.h"
#include "../../../test/gtest.h"

#ifndef DATA_DIR
#define DATA_DIR ""
#endif

#define xstr(arg) str(arg)
#define str(s) #s

class TestChecksum : public ::testing::Test {
    virtual void SetUp() {
        in.open(xstr(DATA_DIR) "checksum.in");
        if (!in) in.open("checksum.in");
        ASSERT_TRUE(!!in);
        uint32_t value;
        std::string str;

        while (getline(in, str)) {
            std::stringstream ss(str);
            ss.imbue(std::locale::classic());
            ss >> value >> str;
            cases.push_back(std::make_pair(value, str));
        }

        in.close();
    }

    virtual void TearDown() { cases.clear(); }

protected:
    std::ifstream in;
    std::vector<std::pair<uint32_t, std::string> > cases;
};

TEST_F(TestChecksum, crc32c_hw) {
    if (is_crc32c_hw_available()) {
        auto start = std::chrono::system_clock::now();
        for (size_t i = 0; i < cases.size(); ++i) {
            size_t len = cases[i].second.length();
            const char* data = cases[i].second.c_str();

            auto crc = crc32c_hw(reinterpret_cast<const uint8_t*>(data), len, 0);
            EXPECT_EQ(cases[i].first, crc);
        }
        int time_cost = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now() - start).count();
        printf("crc32c_hw time spent: %dns \n", time_cost);
    } else {
        std::cout << "skip crc32c_hw test on unsupported paltform." << std::endl;
    }
}

TEST_F(TestChecksum, crc32c_sw) {
    auto start = std::chrono::system_clock::now();
    for (size_t i = 0; i < cases.size(); ++i) {
        size_t len = cases[i].second.length();
        const char* data = cases[i].second.c_str();

<<<<<<< HEAD
        auto crc = crc32c_sw(reinterpret_cast<const uint8_t*>(data), len, 0);
        EXPECT_EQ(cases[i].first, crc);
=======
#pragma GCC diagnostic ignored "-Wstrict-aliasing"
void do_test_crc(const char* name, CRC32C calcurlator) {
    return do_test_crc(name, (CRC64ECMA&)calcurlator, offsetof(test_case, crc32c));
}

void do_test_crc_small(CRC64ECMA calc_sw, CRC64ECMA calc_hw, uint16_t begin, uint16_t end) {
    unsigned char buf[64 * 1024 + 16];
    for (uint16_t i = 0; i < begin; ++i) buf[i] = 'a' + i % 26;
    for (uint16_t i = begin; i < end; ++i) {
        auto crc_sw = calc_sw(buf, i, 0);
        auto crc_hw = calc_hw(buf, i, 0);
        if (crc_sw != crc_hw) printf("i=%d\n", i);
        EXPECT_EQ(crc_sw, crc_hw);
        buf[i] = 'a' + i % 26;
    }
}

inline void do_test_crc_small(CRC32C calc_sw, CRC32C calc_hw, uint16_t begin, uint16_t end) {
    do_test_crc_small((CRC64ECMA&)calc_sw, (CRC64ECMA&)calc_hw, begin, end);
}

uint32_t crc32c_hw_simple(const uint8_t *data, size_t nbytes, uint32_t crc);
uint32_t crc32c_hw_portable(const uint8_t *data, size_t nbytes, uint32_t crc);

extern "C" uint32_t crc32_iscsi_crc_ext(const uint8_t* buffer, size_t len, uint32_t crc_init);
#if !defined(__APPLE__)
extern "C" uint32_t crc32_iscsi_00(const uint8_t* buffer, size_t len, uint32_t crc_init);
#else
extern "C" uint32_t crc32_iscsi_00(const uint8_t* buffer, size_t len, uint32_t crc_init)
               asm("crc32_iscsi_00");
#endif

#if defined(__x86_64__)
#define crc32c_hw_asm crc32_iscsi_00
#define crc32c_hw_asm_name "crc32c_hw_asm(crc32_iscsi_00)"
#elif defined(__aarch64__)
#define crc32c_hw_asm crc32_iscsi_crc_ext
#define crc32c_hw_asm_name "crc32c_hw_asm(crc32_iscsi_crc_ext)"
#endif

TEST(TestChecksum, crc32c_hw_simple) {
    do_test_crc("crc32c_hw_simple", crc32c_hw_simple);
}

TEST(TestChecksum, crc32c_hw_portable) {
    do_test_crc("crc32c_hw_portable", crc32c_hw_portable);
}

TEST(TestChecksum, crc32c_hw_asm) {
    do_test_crc(crc32c_hw_asm_name, crc32c_hw_asm);
}

TEST(TestChecksum, crc32c_sw) {
    do_test_crc("crc32c_sw", crc32c_sw);
}

TEST(TestChecksum, crc32c_auto) {
#if defined(__x86_64__)
    const bool has_hw = __builtin_cpu_supports("sse4.2") &&
                        __builtin_cpu_supports("pclmul");
    ASSERT_EQ(has_hw, is_crc32c_hw_available());
#endif
    // The smallest three-way CRC32C block uses three 64-byte chunks.
    alignas(8) uint8_t buf[3 * 64] = {1};
    EXPECT_EQ(crc32c_sw(buf, sizeof(buf), 0), crc32c(buf, sizeof(buf)));
}

TEST(TestChecksum, crc32c_hw_small) {
    do_test_crc_small(crc32c_sw, crc32c_hw_portable, 0, 4000);
}

void do_perf_crc(const char* name, CRC32C crc32c, unsigned long size) {
    const unsigned long SIZE = 1 * 1024 * 1024 * 1024;
    __attribute__((aligned(16)))
    static unsigned char buf[SIZE+1];
    if (size > SIZE) size = SIZE;
    memset(buf+1, 0, size);
    auto start = std::chrono::system_clock::now();
    unsigned long rounds = SIZE / size * 10;
    for (auto i = rounds; i; --i) {
        crc32c(buf+1, size, 0); // test for memory un-alignment
    }
    unsigned long time_cost = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now() - start).count();
    auto perf = size * rounds / (double(time_cost) / 1000 / 1000) / 1024 / 1024 / 1024;
    printf("%s (%lu bytes * %lu rounds = %lu GB), time spent: %lu us (%0.2f GB/s)\n",
        name, size, rounds, rounds * size / SIZE, time_cost, perf);
}

inline void do_perf_crc(const char* name, CRC64ECMA crc64ecma, unsigned long size) {
    return do_perf_crc(name, (CRC32C&)crc64ecma, size);
}

const size_t _128KB = 128 * 1024;
const size_t _1GB = 1024 * 1024 * 1024;

TEST(Perf, crc32c_hw_simple) {
    do_perf_crc("crc32c_hw_simple", crc32c_hw_simple, _128KB);
    do_perf_crc("crc32c_hw_simple", crc32c_hw_simple, _1GB);
}

TEST(Perf, crc32c_hw_portable) {
    do_perf_crc("crc32c_hw_portable", crc32c_hw_portable, _128KB);
    do_perf_crc("crc32c_hw_portable", crc32c_hw_portable, _1GB);
}

TEST(Perf, crc32c_hw_asm) {
    do_perf_crc(crc32c_hw_asm_name, crc32c_hw_asm, _128KB);
    do_perf_crc(crc32c_hw_asm_name, crc32c_hw_asm, _1GB);
}

TEST(Perf, crc32c_sw) {
    do_perf_crc("crc32c_sw", crc32c_sw, _128KB);
    do_perf_crc("crc32c_sw", crc32c_sw, _1GB);
}

void do_test64(const char* name, CRC64ECMA crc64ecma) {
    auto start = std::chrono::system_clock::now();
    for (int i = 0; i < 100; ++i)
    for (auto& c: cases) {
        auto crc64 = crc64ecma((uint8_t*)c.s.data(), c.s.length(), 0);
        if (crc64 != c.crc64ecma) puts(c.s.data());
        EXPECT_EQ(crc64, c.crc64ecma);
>>>>>>> 60e7d38 ([Backport][0.10 to 0.9] | fix(checksum): require PCLMULQDQ for x86 CRC32C acceleration (#1817) (#1820) (#1825))
    }
    int time_cost = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now() - start).count();
    printf("crc32c_sw time spent: %dns \n", time_cost);
}

int main(int argc, char **argv)
{
    if (!photon::is_using_default_engine()) return 0;
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}