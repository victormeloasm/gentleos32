// --------------------------------------------------------------------------------------
// Copyright (c) 2014-2026 luke8086
// Distributed under the terms of GPL-2 License
// --------------------------------------------------------------------------------------
// File: rand.c - Random number generator
// --------------------------------------------------------------------------------------

#include <kernel.h>

/*
 * ChaCha20 based DRBG.
 *
 * This is a large upgrade from xorshift32: the generator state is 256 bits and
 * output is produced by the ChaCha20 block function.  It still cannot promise
 * OS-grade CSPRNG security on machines without a real entropy source; early
 * boot entropy in a tiny hobby kernel is scarce.  When available, RDSEED and
 * RDRAND are mixed in.  Otherwise we mix RTC/PIT/TSC/timer/multiboot data and
 * keep stirring timing jitter before refills.
 */

enum {
    CHACHA_BLOCK_WORDS = 16,
    CHACHA_KEY_WORDS = 8,
    CHACHA_NONCE_WORDS = 3,
    RAND_BUF_WORDS = 8,
    RAND_EXTRA_STIR_WORDS = 8,
};

static uint32_t rand_key[CHACHA_KEY_WORDS];
static uint32_t rand_nonce[CHACHA_NONCE_WORDS];
static uint32_t rand_counter;
static uint32_t rand_buf[RAND_BUF_WORDS];
static uint32_t rand_buf_pos = RAND_BUF_WORDS;
static uint32_t rand_stir_count;
static int rand_is_initialized;
static int rand_has_tsc;
static int rand_has_rdrand;
static int rand_has_rdseed;

static uint32_t
rand_rotl32(uint32_t x, uint32_t n)
{
    return (x << n) | (x >> ((32 - n) & 31));
}

static uint32_t
rand_mix32(uint32_t x)
{
    /* MurmurHash3 finalizer: good avalanche for entropy bookkeeping. */
    x ^= x >> 16;
    x *= 0x85ebca6b;
    x ^= x >> 13;
    x *= 0xc2b2ae35;
    x ^= x >> 16;

    return x;
}

static void
rand_quarter_round(uint32_t x[CHACHA_BLOCK_WORDS], uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
    x[a] += x[b]; x[d] = rand_rotl32(x[d] ^ x[a], 16);
    x[c] += x[d]; x[b] = rand_rotl32(x[b] ^ x[c], 12);
    x[a] += x[b]; x[d] = rand_rotl32(x[d] ^ x[a], 8);
    x[c] += x[d]; x[b] = rand_rotl32(x[b] ^ x[c], 7);
}

static void
rand_chacha_block(uint32_t out[CHACHA_BLOCK_WORDS])
{
    uint32_t x[CHACHA_BLOCK_WORDS] = {
        0x61707865, 0x3320646e, 0x79622d32, 0x6b206574,
        rand_key[0], rand_key[1], rand_key[2], rand_key[3],
        rand_key[4], rand_key[5], rand_key[6], rand_key[7],
        rand_counter, rand_nonce[0], rand_nonce[1], rand_nonce[2],
    };

    for (uint32_t i = 0; i < CHACHA_BLOCK_WORDS; ++i) {
        out[i] = x[i];
    }

    for (uint32_t i = 0; i < 10; ++i) {
        rand_quarter_round(out, 0, 4, 8, 12);
        rand_quarter_round(out, 1, 5, 9, 13);
        rand_quarter_round(out, 2, 6, 10, 14);
        rand_quarter_round(out, 3, 7, 11, 15);
        rand_quarter_round(out, 0, 5, 10, 15);
        rand_quarter_round(out, 1, 6, 11, 12);
        rand_quarter_round(out, 2, 7, 8, 13);
        rand_quarter_round(out, 3, 4, 9, 14);
    }

    for (uint32_t i = 0; i < CHACHA_BLOCK_WORDS; ++i) {
        out[i] += x[i];
    }

    ++rand_counter;
    if (rand_counter == 0) {
        ++rand_nonce[0];
        if (rand_nonce[0] == 0) {
            ++rand_nonce[1];
            if (rand_nonce[1] == 0) {
                ++rand_nonce[2];
            }
        }
    }
}

static int
rand_cpu_has_cpuid(void)
{
    uint32_t before = cpu_get_eflags();
    uint32_t changed = before ^ (1u << 21);
    uint32_t after;

    cpu_set_eflags(changed);
    after = cpu_get_eflags();
    cpu_set_eflags(before);

    return ((after ^ before) & (1u << 21)) != 0;
}

static void
rand_cpuid(uint32_t leaf, uint32_t subleaf, uint32_t *eax, uint32_t *ebx, uint32_t *ecx, uint32_t *edx)
{
    __asm__ volatile ("cpuid"
                      : "=a" (*eax), "=b" (*ebx), "=c" (*ecx), "=d" (*edx)
                      : "a" (leaf), "c" (subleaf));
}

static void
rand_detect_cpu_features(void)
{
    uint32_t eax, ebx, ecx, edx;
    uint32_t max_leaf;

    if (!rand_cpu_has_cpuid()) {
        return;
    }

    rand_cpuid(0, 0, &eax, &ebx, &ecx, &edx);
    max_leaf = eax;

    if (max_leaf >= 1) {
        rand_cpuid(1, 0, &eax, &ebx, &ecx, &edx);
        rand_has_tsc = (edx & (1u << 4)) != 0;
        rand_has_rdrand = (ecx & (1u << 30)) != 0;
    }

    if (max_leaf >= 7) {
        rand_cpuid(7, 0, &eax, &ebx, &ecx, &edx);
        rand_has_rdseed = (ebx & (1u << 18)) != 0;
    }
}

static uint32_t
rand_read_tsc(void)
{
    uint32_t lo, hi;

    if (!rand_has_tsc) {
        return 0;
    }

    __asm__ volatile ("rdtsc" : "=a" (lo), "=d" (hi));

    return lo ^ rand_rotl32(hi, 16);
}

static int
rand_read_rdrand(uint32_t *out)
{
    uint8_t ok;
    uint32_t value;

    if (!rand_has_rdrand) {
        return 0;
    }

    for (uint32_t i = 0; i < 10; ++i) {
        /* rdrand eax */
        __asm__ volatile (".byte 0x0f, 0xc7, 0xf0; setc %1"
                          : "=a" (value), "=qm" (ok)
                          :
                          : "cc");
        if (ok) {
            *out = value;
            return 1;
        }
    }

    return 0;
}

static int
rand_read_rdseed(uint32_t *out)
{
    uint8_t ok;
    uint32_t value;

    if (!rand_has_rdseed) {
        return 0;
    }

    for (uint32_t i = 0; i < 32; ++i) {
        /* rdseed eax */
        __asm__ volatile (".byte 0x0f, 0xc7, 0xf8; setc %1"
                          : "=a" (value), "=qm" (ok)
                          :
                          : "cc");
        if (ok) {
            *out = value;
            return 1;
        }
    }

    return 0;
}

static uint32_t
rand_read_pit(void)
{
    uint8_t lo, hi;

    /* Latch PIT channel 0, then read its current 16-bit counter value. */
    outb(0x00, 0x43);
    lo = inb(0x40);
    hi = inb(0x40);

    return ((uint32_t)hi << 8) | lo;
}

static void
rand_absorb(uint32_t word)
{
    uint32_t i = rand_stir_count++;
    uint32_t m = rand_mix32(word ^ rand_read_tsc() ^ (0x9e3779b9u * (i + 1)));

    rand_key[i & 7] ^= m;
    rand_key[(i + 3) & 7] += rand_rotl32(m, (i + 11) & 31);
    rand_nonce[i % 3] ^= rand_mix32(m + i);
    rand_counter += rand_mix32(m ^ rand_counter ^ i);
    rand_buf_pos = RAND_BUF_WORDS;
}

static void
rand_absorb_time(void)
{
    time_st t;

    krn_rtc_get_time(&t);

    rand_absorb(((uint32_t)t.year << 16) | ((uint32_t)t.month << 8) | t.day);
    rand_absorb(((uint32_t)t.hour << 16) | ((uint32_t)t.minute << 8) | t.second);
}

static void
rand_absorb_system(void)
{
    uint32_t eax, ebx, ecx, edx;
    uint32_t hw;
    uint32_t stack_word = (uint32_t)&hw;
    mboot_info_st *m = krn_core_mboot_info;

    rand_absorb((uint32_t)&krn_link_start);
    rand_absorb((uint32_t)&krn_link_end);
    rand_absorb(stack_word);
    rand_absorb(krn_timer_get_msecs());
    rand_absorb(rand_read_pit());
    rand_absorb(rand_read_tsc());

    if (m != NULL) {
        rand_absorb(m->flags);
        rand_absorb(m->mem_lower);
        rand_absorb(m->mem_upper);
        rand_absorb((uint32_t)m->boot_loader_name);
        rand_absorb((uint32_t)m->fb_addr);
        rand_absorb(m->fb_pitch ^ m->fb_width ^ (m->fb_height << 16));
    }

    if (rand_cpu_has_cpuid()) {
        rand_cpuid(0, 0, &eax, &ebx, &ecx, &edx);
        rand_absorb(eax);
        rand_absorb(ebx);
        rand_absorb(ecx);
        rand_absorb(edx);
    }

    for (uint32_t i = 0; i < RAND_EXTRA_STIR_WORDS; ++i) {
        if (rand_read_rdseed(&hw) || rand_read_rdrand(&hw)) {
            rand_absorb(hw);
        }
    }
}

static void
rand_stir_fast(void)
{
    uint32_t hw;

    rand_absorb(krn_timer_get_msecs());
    rand_absorb(rand_read_pit());
    rand_absorb(rand_read_tsc());

    if (rand_read_rdseed(&hw) || rand_read_rdrand(&hw)) {
        rand_absorb(hw);
    }
}

static void
rand_refill(void)
{
    uint32_t block[CHACHA_BLOCK_WORDS];

    rand_stir_fast();
    rand_chacha_block(block);

    /* Hidden half rekeys the DRBG; visible half becomes rand() output. */
    for (uint32_t i = 0; i < CHACHA_KEY_WORDS; ++i) {
        rand_key[i] ^= block[i];
    }

    for (uint32_t i = 0; i < RAND_BUF_WORDS; ++i) {
        rand_buf[i] = block[i + CHACHA_KEY_WORDS];
    }

    rand_buf_pos = 0;
}

global void
rand_init(void)
{
    /* Non-secret boot constants; real unpredictability is absorbed below. */
    rand_key[0] = 0x61707865;
    rand_key[1] = 0x3320646e;
    rand_key[2] = 0x79622d32;
    rand_key[3] = 0x6b206574;
    rand_key[4] = 0x243f6a88;
    rand_key[5] = 0x85a308d3;
    rand_key[6] = 0x13198a2e;
    rand_key[7] = 0x03707344;
    rand_nonce[0] = 0xa4093822;
    rand_nonce[1] = 0x299f31d0;
    rand_nonce[2] = 0x082efa98;
    rand_counter = 1;
    rand_buf_pos = RAND_BUF_WORDS;
    rand_stir_count = 0;

    rand_detect_cpu_features();
    rand_absorb_time();
    rand_absorb_system();

    for (uint32_t i = 0; i < 4; ++i) {
        rand_refill();
        rand_buf_pos = RAND_BUF_WORDS;
    }

    rand_is_initialized = 1;
}

global uint32_t
rand(void)
{
    if (!rand_is_initialized) {
        rand_init();
    }

    if (rand_buf_pos >= RAND_BUF_WORDS) {
        rand_refill();
    }

    return rand_buf[rand_buf_pos++];
}
