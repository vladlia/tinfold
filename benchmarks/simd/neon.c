// Same packed layout and checksum as bench.tin. Clang specializes each shape.
#include <arm_neon.h>
#include <stdio.h>
#include <time.h>

enum { K = 256 };
static double ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

// Convert four lanes using binary16 as an exact intermediate.
static inline float32x4_t fp8(uint32_t word) {
    uint16x4_t b = vget_low_u16(vmovl_u8(vcreate_u8(word)));
    uint16x4_t mag = vand_u16(b, vdup_n_u16(127));
    uint16x4_t code = vbsl_u16(vceq_u16(mag, vdup_n_u16(127)),
                               vdup_n_u16(0x7e00), vshl_n_u16(mag, 7));
    uint16x4_t sign = vshl_n_u16(vand_u16(b, vdup_n_u16(128)), 8);
    return vmulq_n_f32(vcvt_f32_f16(vreinterpret_f16_u16(vorr_u16(sign, code))), 256);
}

static inline float32x4_t fp4(uint16_t word) {
    int16x4_t shifts = {0, -4, -8, -12};
    uint16x4_t b = vshl_u16(vdup_n_u16(word), shifts);
    uint16x4_t mag = vshl_n_u16(vand_u16(b, vdup_n_u16(7)), 9);
    uint16x4_t sign = vshl_n_u16(vand_u16(b, vdup_n_u16(8)), 12);
    return vmulq_n_f32(vcvt_f32_f16(vreinterpret_f16_u16(vorr_u16(sign, mag))), 16384);
}

static inline __attribute__((always_inline))
void bench(int R, int C, size_t reps, int bits) {
    float a[K][R][4], b[K][C][4];
    float16_t halves[K][C][4];
    uint32_t bytes[K][C];
    uint16_t nibbles[K][C];
    const uint32_t e4m3[] = {0, 56, 64, 68};
    const uint16_t e2m1[] = {0, 2, 4, 5};
    for (int p = 0; p < K; ++p) {
        for (int j = 0; j < R; ++j)
            for (int i = 0; i < 4; ++i)
                a[p][j][i] = (p + i + j * 4) % 7;
        for (int j = 0; j < C; ++j) {
            bytes[p][j] = nibbles[p][j] = 0;
            for (int i = 0; i < 4; ++i) {
                int v = p * 3 + 1 + i + j * 4;
                b[p][j][i] = v % 11;
                halves[p][j][i] = v % 4;
                bytes[p][j] |= e4m3[v % 4] << (8 * i);
                nibbles[p][j] |= e2m1[v % 4] << (4 * i);
            }
        }
    }

    size_t total = 0;
    double start = ms();
    for (size_t n = 0; n < reps; ++n) {
        a[0][0][0] = n & 7;
        float32x4_t acc[8][3] = {0};
        for (int p = 0; p < K; ++p) {
#pragma clang loop unroll(full)
            for (int g = 0; g < R; ++g) {
                float32x4_t x = vld1q_f32(a[p][g]);
#pragma clang loop unroll(full)
                for (int j = 0; j < C; ++j) {
                    float32x4_t y;
                    if (bits == 32) y = vld1q_f32(b[p][j]);
                    else if (bits == 16) y = vcvt_f32_f16(vld1_f16(halves[p][j]));
                    else if (bits == 8) y = fp8(bytes[p][j]);
                    else y = fp4(nibbles[p][j]);
                    int r = 4 * g;
                    acc[r][j] = vfmaq_laneq_f32(acc[r][j], y, x, 0);
                    acc[r+1][j] = vfmaq_laneq_f32(acc[r+1][j], y, x, 1);
                    acc[r+2][j] = vfmaq_laneq_f32(acc[r+2][j], y, x, 2);
                    acc[r+3][j] = vfmaq_laneq_f32(acc[r+3][j], y, x, 3);
                }
            }
        }
        float32x4_t sum = vdupq_n_f32(0);
        for (int i = 0; i < 4 * R; ++i)
            for (int j = 0; j < C; ++j)
                sum = vaddq_f32(sum, acc[i][j]);
        total += (size_t)vaddvq_f32(sum);
    }
    printf("%.3f %zu\n", ms() - start, total);
}

int main(int argc, char **argv) {
    (void)argv;
    if (argc == 1) bench(1, 1, 1000000, 32);
    else if (argc == 2) bench(1, 2, 500000, 32);
    else if (argc == 3) bench(2, 2, 250000, 32);
    else if (argc == 4) bench(2, 3, 200000, 32);
    else if (argc == 5) bench(2, 2, 250000, 16);
    else if (argc == 6) bench(2, 2, 250000, 8);
    else bench(2, 2, 250000, 4);
}
