#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

#if defined(__x86_64__)
#include <immintrin.h>
#elif defined(__aarch64__)
#include <arm_neon.h>
#endif

// Only the letters of ASCII, like git log -i does for a plain string.
inline uint8_t lower(uint8_t c) { return c >= 'A' && c <= 'Z' ? c | 32 : c; }

// Substring search. It checks two rare bytes of the pattern at 32 positions at once with AVX2, at 16 with NEON.
class Finder {
public:
    Finder(std::string_view pattern, bool ignore_case) : pattern_(pattern), ignore_case_(ignore_case) {
        if (ignore_case)
            for (char& c : pattern_) c = lower(c);
        second_ = pattern_.size() - 1;
        for (size_t i = 0; i < pattern_.size(); i++)
            if (rarity(pattern_[i]) > rarity(pattern_[first_])) first_ = i;
        for (size_t i = 0; i < pattern_.size(); i++)
            if (i != first_ && (second_ == first_ || rarity(pattern_[i]) > rarity(pattern_[second_]))) second_ = i;
#if defined(__x86_64__)
        avx2_ = __builtin_cpu_supports("avx2");
#endif
    }

    size_t size() const { return pattern_.size(); }

    // Calls found(position) for every match, overlapping ones too, until it returns false.
    // May read up to 31 bytes past the text, see kTextPadding.
    template <class Found>
    void each(const uint8_t* text, size_t size, Found found) const {
        if (size < pattern_.size()) return;
#if defined(__x86_64__)
        if (avx2_) return each_avx2(text, size, found);
#elif defined(__aarch64__)
        return each_neon(text, size, found);
#endif
        for (size_t at = 0; at <= size - pattern_.size(); at++)
            if (equal(text + at) && !found(at)) return;
    }

    bool matches(const uint8_t* text, size_t size) const {
        bool any = false;
        each(text, size, [&](size_t) {
            any = true;
            return false;
        });
        return any;
    }

    // Counts like git does: matches do not overlap.
    int count(const uint8_t* text, size_t size) const {
        int total = 0;
        size_t next = 0;
        each(text, size, [&](size_t at) {
            if (at >= next) {
                total++;
                next = at + pattern_.size();
            }
            return true;
        });
        return total;
    }

    // Is the pattern at the start of this text, which is at least as long?
    bool equal(const uint8_t* text) const {
        if (!ignore_case_) return memcmp(text, pattern_.data(), pattern_.size()) == 0;
        for (size_t i = 0; i < pattern_.size(); i++)
            if (lower(text[i]) != uint8_t(pattern_[i])) return false;
        return true;
    }

private:
    static int rarity(char c) {
        if (std::string_view("etaoinsr _,.()").find(c) != std::string_view::npos) return 0;
        return c >= 'a' && c <= 'z' ? 1 : 2;
    }

    // Upper and lower case of a letter differ in one bit. This is that bit if it does not matter here.
    char case_bit(size_t i) const { return ignore_case_ && pattern_[i] >= 'a' && pattern_[i] <= 'z' ? 32 : 0; }

#if defined(__x86_64__)
    template <class Found>
    __attribute__((target("avx2"))) void each_avx2(const uint8_t* text, size_t size, Found found) const {
        size_t last = size - pattern_.size();
        const __m256i first_byte = _mm256_set1_epi8(pattern_[first_]), first_case = _mm256_set1_epi8(case_bit(first_));
        const __m256i second_byte = _mm256_set1_epi8(pattern_[second_]), second_case = _mm256_set1_epi8(case_bit(second_));
        for (size_t i = 0; i <= last; i += 32) {
            __m256i a = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(text + i + first_));
            __m256i b = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(text + i + second_));
            a = _mm256_cmpeq_epi8(_mm256_or_si256(a, first_case), first_byte);
            b = _mm256_cmpeq_epi8(_mm256_or_si256(b, second_case), second_byte);
            for (uint32_t bits = _mm256_movemask_epi8(_mm256_and_si256(a, b)); bits; bits &= bits - 1) {
                size_t at = i + __builtin_ctz(bits);
                if (at > last) return;
                if (equal(text + at) && !found(at)) return;
            }
        }
    }

    bool avx2_ = false;
#elif defined(__aarch64__)
    template <class Found>
    void each_neon(const uint8_t* text, size_t size, Found found) const {
        size_t last = size - pattern_.size();
        const uint8x16_t first_byte = vdupq_n_u8(pattern_[first_]), first_case = vdupq_n_u8(case_bit(first_));
        const uint8x16_t second_byte = vdupq_n_u8(pattern_[second_]), second_case = vdupq_n_u8(case_bit(second_));
        for (size_t i = 0; i <= last; i += 16) {
            uint8x16_t a = vceqq_u8(vorrq_u8(vld1q_u8(text + i + first_), first_case), first_byte);
            uint8x16_t b = vceqq_u8(vorrq_u8(vld1q_u8(text + i + second_), second_case), second_byte);
            // NEON has no movemask. This narrows every byte to four bits, of which one is kept.
            uint8x8_t narrow = vshrn_n_u16(vreinterpretq_u16_u8(vandq_u8(a, b)), 4);
            uint64_t bits = vget_lane_u64(vreinterpret_u64_u8(narrow), 0) & 0x1111111111111111;
            for (; bits; bits &= bits - 1) {
                size_t at = i + __builtin_ctzll(bits) / 4;
                if (at > last) return;
                if (equal(text + at) && !found(at)) return;
            }
        }
    }
#endif

    std::string pattern_;
    bool ignore_case_;
    size_t first_ = 0;
    size_t second_ = 0;
};
