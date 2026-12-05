// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>

#define XXH_INLINE_ALL
#include "../../../external/xxhash/xxhash.h"

namespace nvn::fingerprint {

constexpr size_t kMinBytes = 1024;
constexpr size_t kPrefetchAhead = 64 * 1024;

inline uint64_t contiguous(const uint8_t* data, size_t bytes, size_t logical_size) {
    return XXH3_64bits(data, bytes) ^ (logical_size * XXH_PRIME64_1);
}

// Standard XXH3 of the concatenated samples and tail. Each sample is one XXH3
// stripe, so the executor can feed it in place without packing a scratch buffer.
template<size_t Step, size_t Tail>
uint64_t sampled(const uint8_t* data, size_t size, bool prefetch) {
    static_assert(Tail >= XXH_STRIPE_LEN && Tail % XXH_STRIPE_LEN == 0);
    constexpr size_t stripe = XXH_STRIPE_LEN;
    constexpr size_t ahead = kPrefetchAhead / Step;
    constexpr size_t stripes_per_block = (sizeof(XXH3_kSecret) - stripe) / XXH_SECRET_CONSUME_RATE;
    const uint8_t* scramble_secret = XXH3_kSecret + sizeof(XXH3_kSecret) - stripe;
    const size_t samples = 1 + (size - stripe) / Step;
    XXH_ALIGN(XXH_ACC_ALIGN) xxh_u64 accumulators[XXH_ACC_NB] = XXH3_INIT_ACC;
    size_t secret_stripe = 0;
    auto consume = [&](const uint8_t* p) {
        XXH3_accumulate_512(accumulators, p, XXH3_kSecret + secret_stripe * XXH_SECRET_CONSUME_RATE);
        if (++secret_stripe == stripes_per_block) {
            XXH3_scrambleAcc(accumulators, scramble_secret);
            secret_stripe = 0;
        }
    };
    if (prefetch) {
        for (size_t i = 0; i < std::min(samples, ahead); ++i) __builtin_prefetch(data + i * Step);
    }
    for (size_t i = 0; i < samples; ++i) {
        if (prefetch && i + ahead < samples) __builtin_prefetch(data + (i + ahead) * Step);
        consume(data + i * Step);
    }
    for (size_t at = size - Tail; at < size - stripe; at += stripe) consume(data + at);
    XXH3_accumulate_512(accumulators, data + size - stripe, scramble_secret - XXH_SECRET_LASTACC_START);
    return XXH3_finalizeLong_64b(accumulators, XXH3_kSecret, samples * stripe + Tail) ^ (size * XXH_PRIME64_1);
}

} // namespace nvn::fingerprint
