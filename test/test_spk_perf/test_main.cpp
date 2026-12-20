#include <unity.h>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <vector>
#include <cstring>

// 16-entry 4-bit nibble table (baseline)
static uint32_t calc_crc32_nibble(uint32_t crc, const uint8_t *buf, size_t len) {
    static const uint32_t table[16] = {
        0x00000000, 0x1DB71064, 0x3B6E20C8, 0x26D930AC,
        0x76DC4190, 0x6B6B51F4, 0x4DB26158, 0x5005713C,
        0xEDB88320, 0xF00F9344, 0xD6D6A3E8, 0xCB61B38C,
        0x9B64C2B0, 0x86D3D2D4, 0xA00AE278, 0xBDBDF21C
    };
    crc = ~crc;
    for (size_t i = 0; i < len; ++i) {
        uint8_t b = buf[i];
        crc = table[(crc ^ b) & 0x0F] ^ (crc >> 4);
        crc = table[(crc ^ (b >> 4)) & 0x0F] ^ (crc >> 4);
    }
    return ~crc;
}

// 256-entry 8-bit byte table (optimized)
static const uint32_t CRC32_TABLE_256[256] = {
    0x00000000, 0x77073096, 0xEE0E612C, 0x990951BA, 0x076DC419, 0x706AF48F, 0xE963A535, 0x9E6495A3,
    0x0EDB8832, 0x79DCB8A4, 0xE0D5E91E, 0x97D2D988, 0x09B64C2B, 0x7EB17CBD, 0xE7B82D07, 0x90BF1D91,
    0x1DB71064, 0x6AB020F2, 0xF3B97148, 0x84BE41DE, 0x1ADAD47D, 0x6DDDE4EB, 0xF4D4B551, 0x83D385C7,
    0x136C9856, 0x646BA8C0, 0xFD62F97A, 0x8A65C9EC, 0x14015C4F, 0x63066CD9, 0xFA0F3D63, 0x8D080DF5,
    0x3B6E20C8, 0x4C69105E, 0xD56041E4, 0xA2677172, 0x3C03E4D1, 0x4B04D447, 0xD20D85FD, 0xA50AB56B,
    0x35B5A8FA, 0x42B2986C, 0xDBBBC9D6, 0xACBCF940, 0x32D86CE3, 0x45DF5C75, 0xDCD60DCF, 0xABD13D59,
    0x26D930AC, 0x51DE003A, 0xC8D75180, 0xBFD06116, 0x21B4F4B5, 0x56B3C423, 0xCFBA9599, 0xB8BDA50F,
    0x2802B89E, 0x5F058808, 0xC60CD9B2, 0xB10BE924, 0x2F6F7C87, 0x58684C11, 0xC1611DAB, 0xB6662D3D,
    0x76DC4190, 0x01DB7106, 0x98D220BC, 0xEFD5102A, 0x71B18589, 0x06B6B51F, 0x9FBFE4A5, 0xE8B8D433,
    0x7807C9A2, 0x0F00F934, 0x9609A88E, 0xE10E9818, 0x7F6A0DBB, 0x086D3D2D, 0x91646C97, 0xE6635C01,
    0x6B6B51F4, 0x1C6C6162, 0x856530D8, 0xF262004E, 0x6C0695ED, 0x1B01A57B, 0x8208F4C1, 0xF50FC457,
    0x65B0D9C6, 0x12B7E950, 0x8BBEB8EA, 0xFCB9887C, 0x62DD1DDF, 0x15DA2D49, 0x8CD37CF3, 0xFBD44C65,
    0x4DB26158, 0x3AB551CE, 0xA3BC0074, 0xD4BB30E2, 0x4ADFA541, 0x3DD895D7, 0xA4D1C46D, 0xD3D6F4FB,
    0x4369E96A, 0x346ED9FC, 0xAD678846, 0xDA60B8D0, 0x44042D73, 0x33031DE5, 0xAA0A4C5F, 0xDD0D7CC9,
    0x5005713C, 0x270241AA, 0xBE0B1010, 0xC90C2086, 0x5768B525, 0x206F85B3, 0xB966D409, 0xCE61E49F,
    0x5EDEF90E, 0x29D9C998, 0xB0D09822, 0xC7D7A8B4, 0x59B33D17, 0x2EB40D81, 0xB7BD5C3B, 0xC0BA6CAD,
    0xEDB88320, 0x9ABFB3B6, 0x03B6E20C, 0x74B1D29A, 0xEAD54739, 0x9DD277AF, 0x04DB2615, 0x73DC1683,
    0xE3630B12, 0x94643B84, 0x0D6D6A3E, 0x7A6A5AA8, 0xE40ECF0B, 0x9309FF9D, 0x0A00AE27, 0x7D079EB1,
    0xF00F9344, 0x8708A3D2, 0x1E01F268, 0x6906C2FE, 0xF762575D, 0x806567CB, 0x196C3671, 0x6E6B06E7,
    0xFED41B76, 0x89D32BE0, 0x10DA7A5A, 0x67DD4ACC, 0xF9B9DF6F, 0x8EBEEFF9, 0x17B7BE43, 0x60B08ED5,
    0xD6D6A3E8, 0xA1D1937E, 0x38D8C2C4, 0x4FDFF252, 0xD1BB67F1, 0xA6BC5767, 0x3FB506DD, 0x48B2364B,
    0xD80D2BDA, 0xAF0A1B4C, 0x36034AF6, 0x41047A60, 0xDF60EFC3, 0xA867DF55, 0x316E8EEF, 0x4669BE79,
    0xCB61B38C, 0xBC66831A, 0x256FD2A0, 0x5268E236, 0xCC0C7795, 0xBB0B4703, 0x220216B9, 0x5505262F,
    0xC5BA3BBE, 0xB2BD0B28, 0x2BB45A92, 0x5CB36A04, 0xC2D7FFA7, 0xB5D0CF31, 0x2CD99E8B, 0x5BDEAE1D,
    0x9B64C2B0, 0xEC63F226, 0x756AA39C, 0x026D930A, 0x9C0906A9, 0xEB0E363F, 0x72076785, 0x05005713,
    0x95BF4A82, 0xE2B87A14, 0x7BB12BAE, 0x0CB61B38, 0x92D28E9B, 0xE5D5BE0D, 0x7CDCEFB7, 0x0BDBDF21,
    0x86D3D2D4, 0xF1D4E242, 0x68DDB3F8, 0x1FDA836E, 0x81BE16CD, 0xF6B9265B, 0x6FB077E1, 0x18B74777,
    0x88085AE6, 0xFF0F6A70, 0x66063BCA, 0x11010B5C, 0x8F659EFF, 0xF862AE69, 0x616BFFD3, 0x166CCF45,
    0xA00AE278, 0xD70DD2EE, 0x4E048354, 0x3903B3C2, 0xA7672661, 0xD06016F7, 0x4969474D, 0x3E6E77DB,
    0xAED16A4A, 0xD9D65ADC, 0x40DF0B66, 0x37D83BF0, 0xA9BCAE53, 0xDEBB9EC5, 0x47B2CF7F, 0x30B5FFE9,
    0xBDBDF21C, 0xCABAC28A, 0x53B39330, 0x24B4A3A6, 0xBAD03605, 0xCDD70693, 0x54DE5729, 0x23D967BF,
    0xB3667A2E, 0xC4614AB8, 0x5D681B02, 0x2A6F2B94, 0xB40BBE37, 0xC30C8EA1, 0x5A05DF1B, 0x2D02EF8D
};

static uint32_t calc_crc32_fast(uint32_t crc, const uint8_t *buf, size_t len) {
    crc = ~crc;
    for (size_t i = 0; i < len; ++i) {
        crc = CRC32_TABLE_256[(crc ^ buf[i]) & 0xFF] ^ (crc >> 8);
    }
    return ~crc;
}

static void undelta_baseline(uint8_t *cur, const uint8_t *prev, size_t npx) {
    uint32_t *c = reinterpret_cast<uint32_t *>(cur);
    const uint32_t *p = reinterpret_cast<const uint32_t *>(prev);
    for (size_t i = 0; i < npx / 4; ++i) {
        uint32_t a = c[i], b = p[i];
        uint32_t lo = ((a & 0x00FF00FFu) + (b & 0x00FF00FFu)) & 0x00FF00FFu;
        uint32_t hi = ((((a >> 8) & 0x00FF00FFu) +
                       ((b >> 8) & 0x00FF00FFu)) & 0x00FF00FFu) << 8;
        c[i] = lo | hi;
    }
}

static void undelta_fast(uint8_t *cur, const uint8_t *prev, size_t npx) {
    uint32_t *c = reinterpret_cast<uint32_t *>(cur);
    const uint32_t *p = reinterpret_cast<const uint32_t *>(prev);
    const size_t count = npx / 4;
    for (size_t i = 0; i < count; i += 2) {
        uint32_t a0 = c[i], b0 = p[i];
        uint32_t a1 = c[i + 1], b1 = p[i + 1];

        uint32_t lo0 = ((a0 & 0x00FF00FFu) + (b0 & 0x00FF00FFu)) & 0x00FF00FFu;
        uint32_t hi0 = ((((a0 >> 8) & 0x00FF00FFu) + ((b0 >> 8) & 0x00FF00FFu)) & 0x00FF00FFu) << 8;
        c[i] = lo0 | hi0;

        uint32_t lo1 = ((a1 & 0x00FF00FFu) + (b1 & 0x00FF00FFu)) & 0x00FF00FFu;
        uint32_t hi1 = ((((a1 >> 8) & 0x00FF00FFu) + ((b1 >> 8) & 0x00FF00FFu)) & 0x00FF00FFu) << 8;
        c[i + 1] = lo1 | hi1;
    }
}

void test_crc32_correctness() {
    const uint8_t test_vec[] = "123456789";
    uint32_t nibble_crc = calc_crc32_nibble(0, test_vec, 9);
    uint32_t fast_crc = calc_crc32_fast(0, test_vec, 9);

    TEST_ASSERT_EQUAL_HEX32(0xCBF43926, nibble_crc);
    TEST_ASSERT_EQUAL_HEX32(0xCBF43926, fast_crc);
}

void test_benchmark_crc32() {
    std::vector<uint8_t> buffer(1024 * 1024, 0xA5);

    const auto start_nibble = std::chrono::high_resolution_clock::now();
    uint32_t crc1 = 0;
    for (int i = 0; i < 5; ++i) crc1 = calc_crc32_nibble(crc1, buffer.data(), buffer.size());
    const auto end_nibble = std::chrono::high_resolution_clock::now();
    const auto elapsed_nibble_us = std::chrono::duration_cast<std::chrono::microseconds>(end_nibble - start_nibble).count();

    const auto start_fast = std::chrono::high_resolution_clock::now();
    uint32_t crc2 = 0;
    for (int i = 0; i < 5; ++i) crc2 = calc_crc32_fast(crc2, buffer.data(), buffer.size());
    const auto end_fast = std::chrono::high_resolution_clock::now();
    const auto elapsed_fast_us = std::chrono::duration_cast<std::chrono::microseconds>(end_fast - start_fast).count();

    TEST_ASSERT_EQUAL_HEX32(crc1, crc2);

    std::printf("\n[BENCHMARK] CRC32 Nibble (5MB): %lld us (%.2f MB/s)\n",
                static_cast<long long>(elapsed_nibble_us), 5.0 / (elapsed_nibble_us / 1000000.0));
    std::printf("[BENCHMARK] CRC32 8-bit Fast (5MB): %lld us (%.2f MB/s) -> %.2fx speedup\n",
                static_cast<long long>(elapsed_fast_us), 5.0 / (elapsed_fast_us / 1000000.0),
                static_cast<double>(elapsed_nibble_us) / elapsed_fast_us);
}

void test_benchmark_undelta() {
    constexpr size_t SPK_NPX = 480 * 480;
    std::vector<uint8_t> prev(SPK_NPX, 0x10);
    std::vector<uint8_t> cur1(SPK_NPX, 0x05);
    std::vector<uint8_t> cur2(SPK_NPX, 0x05);

    constexpr int kFrames = 100;
    const auto start1 = std::chrono::high_resolution_clock::now();
    for (int i = 0; i < kFrames; ++i) {
        undelta_baseline(cur1.data(), prev.data(), SPK_NPX);
    }
    const auto end1 = std::chrono::high_resolution_clock::now();
    const auto elapsed1_us = std::chrono::duration_cast<std::chrono::microseconds>(end1 - start1).count();

    const auto start2 = std::chrono::high_resolution_clock::now();
    for (int i = 0; i < kFrames; ++i) {
        undelta_fast(cur2.data(), prev.data(), SPK_NPX);
    }
    const auto end2 = std::chrono::high_resolution_clock::now();
    const auto elapsed2_us = std::chrono::duration_cast<std::chrono::microseconds>(end2 - start2).count();

    TEST_ASSERT_EQUAL_UINT8_ARRAY(cur1.data(), cur2.data(), SPK_NPX);

    std::printf("\n[BENCHMARK] SPK Undelta Baseline (100 frames): %lld us (%.2f us/frame)\n",
                static_cast<long long>(elapsed1_us), static_cast<double>(elapsed1_us) / kFrames);
    std::printf("[BENCHMARK] SPK Undelta Fast (100 frames): %lld us (%.2f us/frame) -> %.2fx speedup\n",
                static_cast<long long>(elapsed2_us), static_cast<double>(elapsed2_us) / kFrames,
                static_cast<double>(elapsed1_us) / elapsed2_us);
}

void test_benchmark_expand_blended_row() {
    constexpr size_t kRowPixels = 480;
    std::vector<uint8_t> a(kRowPixels, 0x20);
    std::vector<uint8_t> b(kRowPixels, 0x80);
    std::vector<uint16_t> dst1(kRowPixels, 0);
    std::vector<uint16_t> dst2(kRowPixels, 0);
    std::vector<uint16_t> palette(256);
    for (int i = 0; i < 256; ++i) palette[i] = static_cast<uint16_t>(i * 257);

    constexpr int kRows = 10000;
    const uint32_t t = 128; // 50% blend
    const uint32_t inverse = 256U - t;

    // Baseline loop (byte-by-byte scalar)
    const auto start1 = std::chrono::high_resolution_clock::now();
    for (int r = 0; r < kRows; ++r) {
        for (size_t i = 0; i < kRowPixels; ++i) {
            const uint32_t index = (a[i] * inverse + b[i] * t) >> 8;
            dst1[i] = palette[index];
        }
    }
    const auto end1 = std::chrono::high_resolution_clock::now();
    const auto elapsed1_us = std::chrono::duration_cast<std::chrono::microseconds>(end1 - start1).count();

    // Fast packed loop (4-byte dwords)
    const auto start2 = std::chrono::high_resolution_clock::now();
    for (int r = 0; r < kRows; ++r) {
        for (size_t i = 0; i < kRowPixels; i += 4) {
            const uint32_t av = *reinterpret_cast<const uint32_t*>(a.data() + i);
            const uint32_t bv = *reinterpret_cast<const uint32_t*>(b.data() + i);

            const uint32_t idx0 = (((av      ) & 0xFFU) * inverse + ((bv      ) & 0xFFU) * t) >> 8;
            const uint32_t idx1 = (((av >>  8) & 0xFFU) * inverse + ((bv >>  8) & 0xFFU) * t) >> 8;
            const uint32_t idx2 = (((av >> 16) & 0xFFU) * inverse + ((bv >> 16) & 0xFFU) * t) >> 8;
            const uint32_t idx3 = (((av >> 24) & 0xFFU) * inverse + ((bv >> 24) & 0xFFU) * t) >> 8;

            dst2[i + 0] = palette[idx0];
            dst2[i + 1] = palette[idx1];
            dst2[i + 2] = palette[idx2];
            dst2[i + 3] = palette[idx3];
        }
    }
    const auto end2 = std::chrono::high_resolution_clock::now();
    const auto elapsed2_us = std::chrono::duration_cast<std::chrono::microseconds>(end2 - start2).count();

    TEST_ASSERT_EQUAL_UINT16_ARRAY(dst1.data(), dst2.data(), kRowPixels);

    std::printf("\n[BENCHMARK] Expand Blended Row Baseline (10,000 lines): %lld us (%.2f ns/line)\n",
                static_cast<long long>(elapsed1_us), (elapsed1_us * 1000.0) / kRows);
    std::printf("[BENCHMARK] Expand Blended Row Fast (10,000 lines): %lld us (%.2f ns/line) -> %.2fx speedup\n",
                static_cast<long long>(elapsed2_us), (elapsed2_us * 1000.0) / kRows,
                static_cast<double>(elapsed1_us) / elapsed2_us);
}

int main(int, char **) {
    UNITY_BEGIN();
    RUN_TEST(test_crc32_correctness);
    RUN_TEST(test_benchmark_crc32);
    RUN_TEST(test_benchmark_undelta);
    RUN_TEST(test_benchmark_expand_blended_row);
    return UNITY_END();
}
