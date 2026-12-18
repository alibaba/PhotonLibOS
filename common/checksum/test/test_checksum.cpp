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

        auto crc = crc32c_sw(reinterpret_cast<const uint8_t*>(data), len, 0);
        EXPECT_EQ(cases[i].first, crc);
    }
    int time_cost = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now() - start).count();
    printf("crc32c_sw time spent: %dns \n", time_cost);
}

TEST_F(TestChecksum, crc32c_auto) {
#if ((defined(__x86_64__) || defined(__i386__)) && defined(__SSE4_2__))
    // Legacy CRC32C hardware path only uses SSE4.2 CRC32 instructions,
    // it does not require PCLMULQDQ.
    const bool has_hw = __builtin_cpu_supports("sse4.2");
    ASSERT_EQ(has_hw, is_crc32c_hw_available());
#elif defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
    ASSERT_TRUE(is_crc32c_hw_available());
#else
    ASSERT_FALSE(is_crc32c_hw_available());
#endif
    // Verify automatic dispatch matches software CRC32C on a small aligned buffer.
    alignas(8) uint8_t buf[3 * 64] = {1};
    EXPECT_EQ(crc32c_sw(buf, sizeof(buf), 0), crc32c(buf, sizeof(buf)));
}

int main(int argc, char **argv)
{
    if (!photon::is_using_default_engine()) return 0;
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}