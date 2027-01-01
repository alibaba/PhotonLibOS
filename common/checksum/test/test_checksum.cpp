#include <photon/common/checksum/crc32c.h>
#include <photon/common/checksum/crc64ecma.h>
#include <chrono>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <unistd.h>
#if defined(__linux__) && defined(__aarch64__)
#include <sys/auxv.h>
#include <asm/hwcap.h>
#endif
#include <photon/common/alog.h>
#include "../../../test/ci-tools.h"
#include "../../../test/gtest.h"

#ifndef DATA_DIR
#define DATA_DIR ""
#endif

#define xstr(arg) str(arg)
#define str(s) #s

struct test_case {
    std::string s;
    uint64_t crc64ecma;
    uint64_t crc32c;
};

std::vector<test_case> cases;

void setup() {
    chdir(xstr(DATA_DIR));
    std::ifstream in("checksum.in"),
                 in2("checksum.crc64");
    ASSERT_TRUE(in && in2);
    uint32_t bytes = 0;
    while (true) {
        uint32_t crc32;
        uint64_t crc64;
        std::string str;
        in >> crc32 >> str;
        in2 >> crc64;
        if (str.empty()) break;
        bytes += str.size();
        cases.push_back({std::move(str), crc64, crc32});
    }
    printf("Loaded %d cases, %d bytes\n", (int)cases.size(), (int)bytes);
}

typedef uint32_t (*CRC32C)(const uint8_t*, size_t, uint32_t);
typedef uint64_t (*CRC64ECMA)(const uint8_t*, size_t, uint64_t);

void do_test_crc(const char* name, CRC64ECMA calcurlator,
            size_t offset = offsetof(test_case, crc64ecma)) {
    auto start = std::chrono::system_clock::now();
    for (int i = 0; i < 100; ++i)
    for (auto& c: cases) {
        auto crc = calcurlator((uint8_t*)c.s.data(), c.s.length(), 0);
        auto shouldbe = *(uint64_t*)((const char*)&c + offset);
        if (crc != shouldbe) puts(c.s.data());
        EXPECT_EQ(crc, shouldbe);
    }
    auto duration = std::chrono::system_clock::now() - start;
    int time_cost = std::chrono::duration_cast<std::chrono::microseconds>(duration).count();
    printf("%s time spent: %d us \n", name, time_cost);
}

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
#elif defined(__linux__) && defined(__aarch64__)
    const auto hwcaps = getauxval(AT_HWCAP);
    const bool has_hw = (hwcaps & HWCAP_CRC32) && (hwcaps & HWCAP_PMULL);
    ASSERT_EQ(has_hw, is_crc32c_hw_available());
#endif
    // The smallest three-way CRC32C block uses three 64-byte chunks.
    alignas(8) uint8_t buf[3 * 64] = {1};
    EXPECT_EQ(crc32c_sw(buf, sizeof(buf), 0), crc32c(buf, sizeof(buf)));
}

TEST(TestChecksum, crc32c_hw_small) {
    do_test_crc_small(crc32c_sw, crc32c_hw_portable, 0, 4000);
}

void do_perf_crc(const char* name, CRC32C crc32c, uint64_t size) {
    const uint64_t SIZE = 1 * 1024 * 1024 * 1024;
    __attribute__((aligned(16)))
    static unsigned char buf[SIZE+1];
    if (size > SIZE) size = SIZE;
    memset(buf+1, 0, size);
    auto start = std::chrono::system_clock::now();
    uint64_t rounds = SIZE / size * 10;
    for (auto i = rounds; i; --i) {
        crc32c(buf+1, size, 0); // test for memory un-alignment
    }
    int64_t time_cost = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now() - start).count();
    auto perf = size * rounds / (double(time_cost) / 1000 / 1000) / 1024 / 1024 / 1024;
    printf("%s (%llu bytes * %llu rounds = %llu GB), time spent: %lld us (%0.2f GB/s)\n",
        name, (unsigned long long)size, (unsigned long long)rounds, (unsigned long long)(rounds * size / SIZE), (long long)time_cost, perf);
}

inline void do_perf_crc(const char* name, CRC64ECMA crc64ecma, uint64_t size) {
    return do_perf_crc(name, (CRC32C&)crc64ecma, size);
}

const size_t _128KB = 128 * 1024;
const size_t _1MB = 1024 * 1024;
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
    // for (int i = 0; i < 100; ++i)
    for (auto& c: cases) {
        auto crc64 = crc64ecma((uint8_t*)c.s.data(), c.s.length(), 0);
        if (crc64 != c.crc64ecma) puts(c.s.data());
        EXPECT_EQ(crc64, c.crc64ecma);
    }
    int time_cost = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now() - start).count();
    printf("%s time spent: %d us \n", name, time_cost);
}

extern "C" uint64_t crc64_ecma_refl_pmull(uint64_t seed, const uint8_t *buf, uint64_t len);
#if !defined(__APPLE__) || !defined(__x86_64__)
extern "C" uint64_t crc64_ecma_refl_by8  (uint64_t seed, const uint8_t *buf, uint64_t len);
#else
extern "C" uint64_t crc64_ecma_refl_by8  (uint64_t seed, const uint8_t *buf, uint64_t len)
               asm("crc64_ecma_refl_by8");
#endif

inline uint64_t crc64ecma_hw_asm(const uint8_t *data, size_t nbytes, uint64_t crc) {
#if defined(__x86_64__)
#define crc64ecma_hw_asm_name "crc64ecma_hw_asm(crc64_ecma_refl_by8)"
    return crc64_ecma_refl_by8(crc, data, nbytes);
#elif defined(__aarch64__)
#define crc64ecma_hw_asm_name "crc64ecma_hw_asm(crc64_ecma_refl_pmull)"
    return crc64_ecma_refl_pmull(crc, data, nbytes);
#endif
}

TEST(TestChecksum, crc64ecma_hw) {
    do_test64("crc64ecma_hw_portable", crc64ecma_hw);
}

TEST(Perf, crc64ecma_hw) {
    do_perf_crc("crc64ecma_hw_portable", crc64ecma_hw, _128KB);
    do_perf_crc("crc64ecma_hw_portable", crc64ecma_hw, _1GB);
}

TEST(Perf, crc64ecma_hw_asm) {
    do_perf_crc(crc64ecma_hw_asm_name, crc64ecma_hw_asm, _128KB);
    do_perf_crc(crc64ecma_hw_asm_name, crc64ecma_hw_asm, _1GB);
}

TEST(Perf, crc64ecma_sw) {
    do_perf_crc("crc64ecma_sw", crc64ecma_sw, _128KB);
    do_perf_crc("crc64ecma_sw", crc64ecma_sw, _1GB);
}

TEST(TestChecksum, crc64ecma_small) {
    do_test_crc_small(&crc64ecma_sw, &crc64ecma_hw, 0, 4000);
}

TEST(TestChecksum, crc64ecma_sw) {
    do_test64("crc64ecma_sw", crc64ecma_sw);
}

TEST(TestChecksum, crc64ecma_hw_asm) {
    do_test64(crc64ecma_hw_asm_name, crc64ecma_hw_asm);
}

TEST(TestChecksum, crc32_combine) {
    const uint32_t N = 10, M = 510;
    unsigned char buf[M * N];
    for (auto& c: buf) c = rand();
    auto x = crc32c_sw(buf, M * N, 0);
    EXPECT_EQ(x, crc32c_hw(buf, M * N, 0));

    for (size_t i = 0; i < 10000; ++i) {
        uint32_t L1 = rand() % (sizeof(buf) / 2);
        uint32_t L2 = sizeof(buf) - L1;
        auto crc1 = crc32c_hw(buf, L1, 0);
        auto crc2 = crc32c_hw(buf + L1, L2, 0);
        EXPECT_EQ(x, crc32c_combine_hw(crc1, crc2, L2));
        EXPECT_EQ(x, crc32c_combine_sw(crc1, crc2, L2));
    }

    uint32_t crc[N] = {0};
    crc32c_series_sw(buf, M, N, crc);
    EXPECT_EQ(x, crc32c_combine_series_sw(crc, M, N));
    EXPECT_EQ(x, crc32c_combine_series_hw(crc, M, N));

    memset(crc, 0, sizeof(crc));
    crc32c_series_hw(buf, M, N, crc);
    EXPECT_EQ(x, crc32c_combine_series_sw(crc, M, N));
    EXPECT_EQ(x, crc32c_combine_series_hw(crc, M, N));

    for (size_t i = 0; i < 10000; ++i) {
        uint32_t L1 = 100 + rand() % 64,
                 L3 = 100 + rand() % 64;
        auto crc1 = crc32c_hw(buf, L1, 0);
        auto crc2 = crc32c_hw(buf + L1, sizeof(buf) - L1 - L3, 0);
        auto crc3 = crc32c_hw(buf + sizeof(buf) - L3, L3, 0);
        EXPECT_EQ(crc2, crc32c_trim_sw({x, sizeof(buf)}, {crc1, L1}, {crc3, L3}));
        EXPECT_EQ(crc2, crc32c_trim_hw({x, sizeof(buf)}, {crc1, L1}, {crc3, L3}));
    }
}

void test_crc64_combine(ALogStringL name,
        uint64_t (*_combine)(uint64_t crc1, uint64_t crc2, uint32_t len2),
        uint64_t (*_trim)(CRC64ECMA_Component all, CRC64ECMA_Component prefix, CRC64ECMA_Component suffix)) {
    LOG_INFO(name);
    const uint32_t N = 10, M = 510;
    unsigned char buf[M * N];
    memset(buf, 0, sizeof(buf));
    *(uint64_t*)buf = 0x1234567890abcdef;
    auto y = crc64ecma_sw(buf, 30, 0);
    auto y1 = crc64ecma_sw(buf, 8, 0);
    EXPECT_EQ(y, crc64ecma_sw(buf+8, 30-8, y1));
    auto y2 = crc64ecma_sw(buf+8, 30-8, 0);
    EXPECT_EQ(y, _combine(y1, y2, 30-8));

    for (auto& c: buf) c = rand();
    auto x = crc64ecma_sw(buf, M * N, 0);
    EXPECT_EQ(x, crc64ecma_hw(buf, M * N, 0));

    for (size_t i = 0; i < 10000; ++i) {
        uint32_t L2 = rand() % (sizeof(buf) / 2);
        uint32_t L1 = sizeof(buf) - L2;
        auto crc1 = crc64ecma_sw(buf, L1, 0);
        auto crc2 = crc64ecma_sw(buf + L1, L2, 0);
        EXPECT_EQ(x, _combine(crc1, crc2, L2));
        EXPECT_EQ(x, crc64ecma_sw(buf + L1, L2, crc1));
    }

    for (size_t i = 0; i < 10000; ++i) {
        uint32_t L1 = 100 + rand() % 64,
                 L3 = 100 + rand() % 64;
        auto crc1 = crc64ecma_hw(buf, L1, 0);
        auto crc2 = crc64ecma_hw(buf + L1, sizeof(buf) - L1 - L3, 0);
        auto crc3 = crc64ecma_hw(buf + sizeof(buf) - L3, L3, 0);
        EXPECT_EQ(_trim({x, sizeof(buf)}, {crc1, L1}, {crc3, L3}), crc2);
    }
}

TEST(TestChecksum, crc64_combine) {
    test_crc64_combine("hw", crc64ecma_combine_hw, crc64ecma_trim_hw);
    test_crc64_combine("sw", crc64ecma_combine_sw, crc64ecma_trim_sw);
}

TEST(Perf, crc32c_hw_series) {
    const uint32_t PART_SIZE = 4096;
    static uint32_t crc[1024*1024];
    auto f = [](const uint8_t *buffer, size_t nbytes, uint32_t) -> uint32_t {
        crc32c_series_hw(buffer, PART_SIZE, nbytes / PART_SIZE, crc);
        return 0;
    };
    do_perf_crc("crc32c_hw_series", f, _128KB);
    do_perf_crc("crc32c_hw_series", f, _1MB);

    auto f_naive = [](const uint8_t *buffer, size_t nbytes, uint32_t) -> uint32_t {
        for (size_t i = 0; i < nbytes / PART_SIZE; ++i)
            crc[i] = crc32c_hw(buffer + i * PART_SIZE, PART_SIZE, 0);
        return 0;
    };
    do_perf_crc("crc32c_hw_series_naive", f_naive, _128KB);
    do_perf_crc("crc32c_hw_series_naive", f_naive, _1MB);
}

int main(int argc, char **argv)
{
    if (!photon::is_using_default_engine()) return 0;
    ::testing::InitGoogleTest(&argc, argv);
    setup();
    return RUN_ALL_TESTS();
}