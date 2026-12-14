// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>

namespace nvn::fault {

// CPU-only metadata, never borrowed resource pointers or guest contents.
struct Binding {
    uint64_t value;       // guest address, texture serial or Vulkan buffer handle
    uint32_t size;        // bytes or format
    uint16_t binding;
    char type;            // UBO, SSBO, texture, image, vertex, color, depth
    uint8_t stage;
};

struct Op {
    uint64_t a, b, c, d;
    uint32_t x, y, z;
    uint32_t first_binding;
    uint16_t flags;
    char kind;
};

struct Submission {
    static constexpr uint32_t max_ops = 4096, max_bindings = 32768;
    uint64_t id = 0, frame = 0, staging = 0, fence = 0;
    uint32_t draws = 0, dispatches = 0, count = 0, bindings = 0;
    Op ops[max_ops];
    Binding refs[max_bindings];

    void begin(uint64_t submit, uint64_t f) {
        id = submit;
        frame = f;
        count = bindings = 0;
    }

    void record(char kind, uint64_t a = 0, uint64_t b = 0, uint64_t c = 0, uint64_t d = 0,
                uint32_t x = 0, uint32_t y = 0, uint32_t z = 0, uint16_t flags = 0) {
        ops[count++ % max_ops] = {a, b, c, d, x, y, z, bindings, flags, kind};
    }

    void bind(char type, uint16_t index, uint64_t value, uint32_t size, uint8_t stage = 0) {
        refs[bindings++ % max_bindings] = {value, size, index, type, stage};
    }

    // Formatting is only reached from the one-shot device-lost callback.
    void dump(FILE* out) const {
        const uint32_t start = count - std::min(count, max_ops);
        const uint32_t first = bindings - std::min(bindings, max_bindings);
        fprintf(out, "submit=%llu frame=%llu fence=%#llx draws=%u dispatches=%u staging_bytes=%llu "
                "ops=%u bindings=%u overwritten_ops=%u overwritten_bindings=%u\n",
                (unsigned long long)id, (unsigned long long)frame, (unsigned long long)fence, draws,
                dispatches, (unsigned long long)staging, count, bindings, start, first);
        for (uint32_t i = start; i < count; ++i) {
            const auto& op = ops[i % max_ops];
            const unsigned long long a = op.a, b = op.b, c = op.c, d = op.d;
            fprintf(out, "  [%u] ", i);
            switch (op.kind) {
            case 'P':
                fprintf(out, "PASS %ux%u area=%llux%llu+%llu+%llu colors=%u depth=%u merged=%u clear=%u",
                        op.x, op.y, a, b, c, d, op.z, op.flags & 1u, (op.flags >> 1) & 1u, (op.flags >> 2) & 1u);
                break;
            case 'D':
                fprintf(out, "DRAW vs=%016llx fs=%016llx index=%#llx indirect=%#llx count=%u instances=%u type=%d",
                        a, b, c, d, op.x, op.y, int(op.flags) - 1);
                break;
            case 'C':
                fprintf(out, "COMP cs=%016llx groups=%ux%ux%u indirect=%#llx gpu=%u", a, op.x, op.y, op.z, b, op.flags);
                break;
            case 'U':
            case 'K':
                fprintf(out, "%s tex=%llu fmt=%llu mip=%llu layer=%llu groups=%ux%ux%u",
                        op.kind == 'U' ? "UNSWIZZLE" : "BC_DECODE", a, b, c, d, op.x, op.y, op.z);
                break;
            case 'S':
                fprintf(out, "SNAP tex=%llu version=%llu %ux%u fmt=%u bindless=%u", a, b, op.x, op.y, op.z, op.flags);
                break;
            case 'M':
                fprintf(out, "MIX_IDX addr=%#llx size=%llu parts=%u cacheable=%u", a, b, op.x, op.flags);
                break;
            case 'R':
                fprintf(out, "READBACK tex=%llu version=%llu order=%llu bytes=%llu mip=%u layer=%u layers=%u fence_copy=%u",
                        a, b, c, d, op.x, op.y, op.z, op.flags);
                break;
            case 'F':
                fprintf(out, "FENCE sync=%#llx flags=%#x", a, op.x);
                break;
            case 'T':
                fprintf(out, "COPY_TEX src=%llu dst=%llu src_mip=%u dst_mip=%u", a, b, op.x, op.y);
                break;
            case 'B':
                fprintf(out, "COPY_BUF src=%#llx dst=%#llx bytes=%llu", a, b, c);
                break;
            }
            const uint32_t end = i + 1 == count ? bindings : ops[(i + 1) % max_ops].first_binding;
            if (op.first_binding < first && end != op.first_binding) fputs(" refs_truncated", out);
            for (uint32_t k = std::max(first, op.first_binding); k < end; ++k) {
                const auto& r = refs[k % max_bindings];
                if (r.type == 'R') {
                    fprintf(out, " extent=%ux%ux%u fmt=%u", uint32_t(r.value >> 32), uint32_t(r.value), r.binding, r.size);
                    continue;
                }
                fprintf(out, " %c%u.%u=%#llx/%u", r.type, r.stage, r.binding, (unsigned long long)r.value, r.size);
            }
            fputc('\n', out);
        }
    }
};

// A single executor records into a slot only after its previous fence completed.
// A presentation or wait thread can take the sealed slots even when it cannot
// acquire the executor mutex. The first device-loss callback owns them forever.
template<size_t N>
class History {
    struct Slot {
        Submission data;
        std::atomic<Submission*> ready{&data};
    };
    Slot slots_[N];
    Submission scratch_;
    Submission* current_ = &scratch_;

public:
    Submission& current() { return *current_; }

    void begin(uint64_t id, uint64_t frame) { current_->begin(id, frame); }

    // Publish before vkQueueSubmit: its own failure must include the attempted work.
    void seal(size_t index, uint64_t fence, uint32_t draws, uint32_t dispatches, uint64_t staging) {
        current_->fence = fence;
        current_->draws = draws;
        current_->dispatches = dispatches;
        current_->staging = staging;
        // Keep the previous submission visible throughout recording. A fence
        // waiter can still be using it until the producer is allowed to reset it.
        auto& ready = slots_[index].ready;
        auto* previous = ready.load(std::memory_order_relaxed);
        if (previous && ready.compare_exchange_strong(previous, current_, std::memory_order_release))
            current_ = previous;
    }

    struct Snapshot {
        struct Item { const Submission* data; size_t index; };
        std::array<Item, N> items;
        size_t count = 0;
    };

    Snapshot take(uint64_t completed, uint64_t observed = 0) {
        Snapshot snapshot{};
        typename Snapshot::Item previous{};
        for (size_t i = 0; i < N; ++i) {
            const auto* s = slots_[i].ready.exchange(nullptr, std::memory_order_acquire);
            if (!s || !s->id) continue;
            // A later fence may already have advanced completed past the
            // fence whose wait returned device loss during slot recycling.
            if (s->id > completed || s->id == observed) snapshot.items[snapshot.count++] = {s, i};
            else if (s->id == completed) previous = {s, i};
        }
        // A present failure may be detected after the executor queue drained.
        if (!snapshot.count && previous.data) snapshot.items[snapshot.count++] = previous;
        std::sort(snapshot.items.begin(), snapshot.items.begin() + snapshot.count,
                  [](const auto& a, const auto& b) { return a.data->id < b.data->id; });
        return snapshot;
    }
};

}  // namespace nvn::fault
