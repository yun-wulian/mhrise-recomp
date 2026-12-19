#include "nnsdk/tick_source.h"

using nnsdk::TickSource;
constexpr auto hz = TickSource::switch_hz;
static_assert(!TickSource::select(hz, hz, false, false).use_clock);
static_assert(!TickSource::select(hz, hz - hz / 100, false, false).use_clock);
static_assert(TickSource::select(hz, hz / 138, false, false).use_clock);
static_assert(TickSource::select(24'000'000, 24'000'000, false, false).frequency == hz);
static_assert(TickSource::select(24'000'000, hz, false, false).use_clock);
static_assert(TickSource::select(hz, 0, false, false).use_clock);
static_assert(TickSource::select(hz, hz, true, true).use_clock);
static_assert(TickSource::select(0, hz, false, true).frequency == hz);
static_assert(TickSource::select(24'000'000, 0, false, true).frequency == 24'000'000);
static_assert(TickSource::from_ns(52) == 0 && TickSource::from_ns(53) == 1);
static_assert(TickSource::from_ns(1'000'000'000) == hz);
static_assert(TickSource::from_ns(9'000'000'000'000'000'000LL) == 9'000'000'000LL * hz);
int main() {}
