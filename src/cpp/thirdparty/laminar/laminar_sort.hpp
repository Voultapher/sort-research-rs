// laminar_sort.hpp -- Laminar sort, canonical C++20 implementation (header-only).
//
// An unstable, adaptive comparison sort: sorting-network kernels, a branch-free cyclic-Lomuto
// quicksort with a sublinear pseudomedian pivot, and a run scanner that feeds a Powersort merge
// stack. Normative description: docs/spec.md. Proofs: docs/theory.md.
//
//     laminar::sort(first, last);                  // std::less<>
//     laminar::sort(first, last, less);            // any strict weak order
//     laminar::sort(first, last, less, seed);      // randomised pivot sampling
//     laminar::sort_no_heap(first, last, less);    // never allocates
//
// Guarantees (spec §1, §9.2):
//   * O(n log n) comparisons and moves in the worst case, O(n + n lg r) for r monotone runs.
//   * O(log n) stack and at most floor(n/2) elements of heap scratch, requested lazily and only
//     when two sorted runs are merged. A failed allocation is not an error.
//   * If the comparator throws, or is not a strict weak order, the range still holds a permutation
//     of its input and no out-of-bounds access occurs. This guarantee assumes that moving and
//     swapping elements does not throw (spec §9.2): such an exception never leaks or corrupts
//     memory, but it may leave moved-from elements in the range, and if it escapes from an unwind
//     guard while a comparator exception is in flight, std::terminate is called. A sort whose
//     comparator does not throw never runs element moves inside a destructor.
//   * Floating-point ranges under std::less / std::greater (and their std::ranges counterparts):
//     NaNs are first separated with whole-element swaps -- before all numbers for an ascending
//     sort, after them for a descending one -- so NaN payloads and the signs of zeros survive.
//     float and double NaNs are recognised by their bit pattern, which also holds in a translation
//     unit built with -ffast-math (preserving the sign of -0.0 / +0.0 still requires IEEE signed
//     zeros, i.e. not -fno-signed-zeros); other floating-point types are tested with `x != x`,
//     which such a build is allowed to fold away.
//
// Iterators: random access and std::permutable. Contiguous iterators are sorted through raw
// pointers; any other iterator, proxy references included, goes through std::ranges::iter_move
// and std::ranges::iter_swap. The comparator is called with lvalues of the value type and with
// whatever the iterator's operator[] returns, bound to a const reference.
//
// Compile-time switches (define before including, as plain integer literals; all are also
// members of laminar::Config):
//   LAMINAR_SCRATCH_DIV   scratch capacity is floor(n / DIV); 0 = never allocate    (default 2)
//   LAMINAR_MERGE_CHAINS  interleaved chains of the co-rank merge   (default 4; 2 on x86)
//   LAMINAR_RUNS          0 = no run scanner: kernels and quicksort only            (default 1)
//   LAMINAR_TOLERANT      0 = strict runs only, no outlier-tolerant extension       (default 1)
//   LAMINAR_GALLOP        0 = no galloping in the merges                            (default 1)
// The values are part of the type laminar::Config and of the inline namespace that holds the
// entry points, so translation units built with different switches can be linked together: each
// instantiates its own functions.

#ifndef LAMINAR_SORT_HPP_INCLUDED
#define LAMINAR_SORT_HPP_INCLUDED

#include <algorithm>
#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>

#ifndef LAMINAR_SCRATCH_DIV
#define LAMINAR_SCRATCH_DIV 2
#endif
#ifndef LAMINAR_MERGE_CHAINS
// Four chains need about 20 live registers; x86 has 16 (spec §2).
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#define LAMINAR_MERGE_CHAINS 2
#else
#define LAMINAR_MERGE_CHAINS 4
#endif
#endif
#ifndef LAMINAR_RUNS
#define LAMINAR_RUNS 1
#endif
#ifndef LAMINAR_TOLERANT
#define LAMINAR_TOLERANT 1
#endif
#ifndef LAMINAR_GALLOP
#define LAMINAR_GALLOP 1
#endif

// The inline namespace of the entry points, e.g. abi_s2_c4_r1_t1_g1: one name per set of switches.
#define LAMINAR_DETAIL_ABI_PASTE(s, c, r, t, g) abi_s##s##_c##c##_r##r##_t##t##_g##g
#define LAMINAR_DETAIL_ABI_EXPAND(s, c, r, t, g) LAMINAR_DETAIL_ABI_PASTE(s, c, r, t, g)
#define LAMINAR_DETAIL_ABI \
    LAMINAR_DETAIL_ABI_EXPAND(LAMINAR_SCRATCH_DIV, LAMINAR_MERGE_CHAINS, LAMINAR_RUNS, LAMINAR_TOLERANT, LAMINAR_GALLOP)

#if defined(__GNUC__) || defined(__clang__)
#define LAMINAR_ALWAYS_INLINE inline __attribute__((always_inline))
#define LAMINAR_LAMBDA_INLINE __attribute__((always_inline))
#define LAMINAR_NOINLINE __attribute__((noinline))
#elif defined(_MSC_VER)
#define LAMINAR_ALWAYS_INLINE __forceinline
#define LAMINAR_LAMBDA_INLINE
#define LAMINAR_NOINLINE __declspec(noinline)
#else
#define LAMINAR_ALWAYS_INLINE inline
#define LAMINAR_LAMBDA_INLINE
#define LAMINAR_NOINLINE
#endif

namespace laminar {

// Compile-time policy; the template arguments are the five switches. Derive from laminar::Config
// and pass the result to sort_with() to change a switch or to observe the sort; the hooks below
// are no-ops that cost nothing.
template <std::size_t ScratchDiv, std::size_t MergeChains, bool Runs, bool Tolerant, bool Gallop>
struct BasicConfig {
    static constexpr std::size_t scratch_div = ScratchDiv;
    static constexpr std::size_t merge_chains = MergeChains;
    static constexpr bool runs = Runs;
    static constexpr bool tolerant = Tolerant;
    static constexpr bool gallop = Gallop;

    // Verification only: always pick v[0] as the pivot, which drives quicksort into its heapsort
    // fallback on presorted input (spec §10.1, test 7).
    static constexpr bool pivot_first = false;

    // Scratch memory. allocate() must not throw; nullptr means "no memory" and is not an error.
    static void* allocate(std::size_t bytes, std::size_t align) noexcept {
        if (align > __STDCPP_DEFAULT_NEW_ALIGNMENT__)
            return ::operator new(bytes, std::align_val_t(align), std::nothrow);
        return ::operator new(bytes, std::nothrow);
    }
    static void deallocate(void* p, std::size_t align) noexcept {
        if (align > __STDCPP_DEFAULT_NEW_ALIGNMENT__)
            ::operator delete(p, std::align_val_t(align));
        else
            ::operator delete(p);
    }

    // Instrumentation hooks.
    struct quicksort_frame {};  // one object lives for the duration of every quicksort frame
    static constexpr void on_heapsort(std::size_t /*n*/) noexcept {}
    static constexpr void on_piece(std::size_t /*start*/, std::size_t /*len*/, bool /*sorted*/) noexcept {}
    static constexpr void on_run_stack(std::size_t /*height*/) noexcept {}
};

// The policies of this translation unit. Their types carry the LAMINAR_* switches, and so does
// the name of the namespace, which keeps every entry point below distinct from the same entry
// point in a translation unit that was built with other switches.
inline namespace LAMINAR_DETAIL_ABI {

// The default policy.
using Config = BasicConfig<LAMINAR_SCRATCH_DIV, LAMINAR_MERGE_CHAINS, LAMINAR_RUNS != 0, LAMINAR_TOLERANT != 0,
                           LAMINAR_GALLOP != 0>;

// The profile behind sort_no_heap(): merges run through a small stack buffer.
using NoHeapConfig =
    BasicConfig<0, LAMINAR_MERGE_CHAINS, LAMINAR_RUNS != 0, LAMINAR_TOLERANT != 0, LAMINAR_GALLOP != 0>;

}  // namespace LAMINAR_DETAIL_ABI

namespace detail {

using std::size_t;
using u64 = std::uint64_t;

template <class T>
inline constexpr bool is_string_view = false;
template <class Char, class Traits>
inline constexpr bool is_string_view<std::basic_string_view<Char, Traits>> = true;

}  // namespace detail

// Customisation point: is calling `Less` on two `T` about as cheap as an integer compare?
// Cheap comparators get the 64-element leaf kernel, a wider sparse-merge window and an unrolled
// run check, all of which spend a few extra comparisons to save branches. The default is true for
// a stateless function object on numbers, enumerations and other trivially copyable values of at
// most 16 bytes, except pointers and string views: ordering those usually means following them,
// which is a cache miss or a memcmp per comparison. Function pointers, std::function and closures
// with captures are never cheap. Specialise it to override the default either way.
template <class Less, class T>
struct is_cheap_comparator
    : std::bool_constant<std::is_empty_v<Less> && (std::is_arithmetic_v<T> || std::is_enum_v<T> ||
                                                   (std::is_trivially_copyable_v<T> && sizeof(T) <= 16 &&
                                                    !std::is_pointer_v<T> && !detail::is_string_view<T>))> {};

namespace detail {

// ---- constants (spec §2) ------------------------------------------------------------------------

inline constexpr size_t net_max = 16;             // largest input sorted by one network
inline constexpr size_t fast_max_size = 16;       // largest element on the fast path, in bytes
inline constexpr size_t leaf_max_cheap = 64;      // T_SMALL for cheap comparators
inline constexpr size_t leaf_max_default = 32;    // T_SMALL otherwise
inline constexpr size_t leaf_max_generic = 20;    // T_SMALL_GENERIC
inline constexpr u64 beta = 2;                    // cost of one pivot sample
inline constexpr size_t bad_div = 8;              // a child above n - n/8 is a bad partition
inline constexpr unsigned kappa = 3;              // melt-rule cost ratio
inline constexpr size_t prefilter = 5;            // PRE
inline constexpr size_t tolerant_min = 8;         // M0
inline constexpr size_t outlier_div = 2;          // stop when outliers > chain / 2
inline constexpr size_t hard_stop = 32;           // non-progress steps that end a tolerant scan
inline constexpr size_t first_stride = 8;         // initial probe stride
inline constexpr size_t sparse_ratio_cheap = 24;  // SPARSE_RATIO, cheap comparator and <= 8 bytes
inline constexpr size_t sparse_ratio_default = 8;
inline constexpr size_t sparse_blocks = 8;       // 4-element blocks skipped before galloping
inline constexpr size_t gallop_dense = 128;      // outputs from one side before a dense merge gallops
inline constexpr size_t gallop_sparse = 32;      // the same for the short side of a sparse merge
inline constexpr size_t gallop_stride = 32;      // first probe distance of a gallop
inline constexpr size_t dense_min = 64;          // shorter side from which the multi-chain merge is used
inline constexpr size_t chain_batch_min = 8;     // fewest steps worth an interleaved batch
inline constexpr size_t plateau_block = 32;      // pairs per branch while a plateau is scanned
inline constexpr size_t run_stack_cap = 66;      // powers are in [1, 63], plus dummy and slack
inline constexpr size_t stack_buffer_max = 512;  // elements in the no-heap merge buffer
inline constexpr size_t stack_buffer_bytes = 16384;
inline constexpr size_t stack_element_max = 4096;  // larger elements get no stack buffer at all
// Lengths are held in size_t, and the node powers of the merge stack need n < 2^62.
inline constexpr int length_bits = std::min(62, std::numeric_limits<size_t>::digits);

// ---- arithmetic ---------------------------------------------------------------------------------

#if defined(__SIZEOF_INT128__)
__extension__ typedef unsigned __int128 u128;
#endif

// 128-bit helpers on 64-bit limbs, for compilers without __int128 (and as a cross-check in tests).
namespace portable {

constexpr u64 mul_high(u64 a, u64 b) noexcept {
    const u64 a0 = a & 0xFFFFFFFFu, a1 = a >> 32, b0 = b & 0xFFFFFFFFu, b1 = b >> 32;
    const u64 mid = a1 * b0 + ((a0 * b0) >> 32);
    return a1 * b1 + (mid >> 32) + (((mid & 0xFFFFFFFFu) + a0 * b1) >> 32);
}

// a * b < c * d without overflow.
constexpr bool product_less(u64 a, u64 b, u64 c, u64 d) noexcept {
    const u64 h1 = mul_high(a, b), h2 = mul_high(c, d);
    return h1 != h2 ? h1 < h2 : a * b < c * d;
}

// floor(x * 2^62 / n) for x < 2n and n < 2^62, by binary long division.
constexpr u64 scaled_midpoint(u64 x, u64 n) noexcept {
    u64 q = x / n, rem = x % n;
    for (int bit = 0; bit < 62; ++bit) {
        rem <<= 1;
        q <<= 1;
        if (rem >= n) {
            rem -= n;
            q |= 1;
        }
    }
    return q;
}

}  // namespace portable

LAMINAR_ALWAYS_INLINE u64 mul_high(u64 a, u64 b) noexcept {
#if defined(__SIZEOF_INT128__)
    return static_cast<u64>((static_cast<u128>(a) * b) >> 64);
#else
    return portable::mul_high(a, b);
#endif
}

inline bool product_less(u64 a, u64 b, u64 c, u64 d) noexcept {
#if defined(__SIZEOF_INT128__)
    return static_cast<u128>(a) * b < static_cast<u128>(c) * d;
#else
    return portable::product_less(a, b, c, d);
#endif
}

constexpr unsigned floor_lg(size_t n) noexcept { return static_cast<unsigned>(std::bit_width(n)) - 1; }

// Exact integer roots by Newton iteration from a power of two that is not below the root.
constexpr size_t isqrt(size_t n) noexcept {
    if (n < 2) return n;
    size_t x = size_t{1} << ((std::bit_width(n) + 1) / 2);
    for (;;) {
        const size_t y = (x + n / x) / 2;
        if (y >= x) return x;
        x = y;
    }
}

constexpr size_t icbrt(size_t n) noexcept {
    if (n < 8) return n != 0;
    size_t x = size_t{1} << ((std::bit_width(n) + 2) / 3);
    for (;;) {
        const size_t y = (2 * x + n / (x * x)) / 3;
        if (y >= x) return x;
        x = y;
    }
}

// L_MIN_RUN (spec §6.1). The no-heap profile accepts at most 16 runs so that its in-place merges
// stay within O(n log n) moves.
constexpr size_t min_run(size_t n, bool no_heap) noexcept {
    if (no_heap) return std::max<size_t>(32, n / 16);
    if (n < 17 * 17) return 32;  // 2 * isqrt(n) <= 32: spare small inputs the divisions
    const size_t s = isqrt(n);
    return std::max({size_t{32}, std::min<size_t>(2 * s, 256), s / 4});
}

// L_STRIDE (spec §6.1): the ceiling of the exponential probe stride.
constexpr size_t max_stride(size_t n) noexcept {
    if (n < 6 * 6 * 6) return 32;  // icbrt(n)^2 <= 25
    const size_t c = icbrt(n);
    return std::max<size_t>(32, c * c);
}

// Powersort node power (spec §7): the number of leading bits shared by the scaled doubled
// midpoints floor(x * 2^62 / n) and floor(y * 2^62 / n), where x < y < 2n and n < 2^62.
// The result is in [1, 63].
inline unsigned merge_power(u64 x, u64 y, u64 n) noexcept {
    if (n < (u64{1} << 31)) {
        // Exact shortcut without a 128-bit division: floor(x * 2^31 / n) is the scaled midpoint
        // shifted right by 31, and since y - x >= 1 > n / 2^31 the two shifted values already
        // differ, so the leading differing bit is the same one.
        return static_cast<unsigned>(std::countl_zero(((x << 31) / n) ^ ((y << 31) / n))) - 31;
    }
#if defined(__SIZEOF_INT128__)
    const u64 zx = static_cast<u64>((static_cast<u128>(x) << 62) / n);
    const u64 zy = static_cast<u64>((static_cast<u128>(y) << 62) / n);
#else
    const u64 zx = portable::scaled_midpoint(x, n), zy = portable::scaled_midpoint(y, n);
#endif
    return static_cast<unsigned>(std::countl_zero(zx ^ zy));
}

// xorshift64 (spec §5.1).
struct Rng {
    u64 s;
    LAMINAR_ALWAYS_INLINE u64 next() noexcept {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return s;
    }
    LAMINAR_ALWAYS_INLINE size_t below(size_t n) noexcept { return static_cast<size_t>(mul_high(next(), n)); }
};

inline constexpr u64 golden = 0x9E3779B97F4A7C15u;

// splitmix64 finaliser: spreads a user seed over all 64 bits.
constexpr u64 mix_seed(u64 seed) noexcept {
    u64 z = seed + golden;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9u;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBu;
    return z ^ (z >> 31);
}

// ---- utilities ----------------------------------------------------------------------------------

// Runs `f` when the scope ends, by return or by exception, unless dismissed. Every function that
// holds elements outside the array while the comparator runs uses one to put them back (§9.2.1).
// The destructor is noexcept: an action that can throw (a move of a generic element) is run with
// run() on the normal path, and is left to the destructor only while an exception unwinds.
template <class F>
class scope_guard {
public:
    explicit scope_guard(F f) : f_(std::move(f)) {}
    scope_guard(const scope_guard&) = delete;
    scope_guard& operator=(const scope_guard&) = delete;
    ~scope_guard() noexcept {
        if (!armed_) return;
        if constexpr (noexcept(f_())) {
            f_();
        } else {
#if defined(__cpp_exceptions)
            try {
                f_();
            } catch (...) {
                // Throwing element moves are outside §9.2's permutation guarantee; suppress a
                // secondary move exception during unwinding instead of calling std::terminate.
            }
#else
            f_();
#endif
        }
    }
    void dismiss() noexcept { armed_ = false; }
    // Runs the action now instead of in the destructor, so that an exception from it propagates.
    void run() {
        armed_ = false;
        f_();
    }

private:
    F f_;
    bool armed_ = true;
};

// A random-access iterator indexed by size_t, so the algorithms below read the same for raw
// pointers and for arbitrary iterators.
template <class It>
struct cursor {
    It it;
    using difference = std::iter_difference_t<It>;
    decltype(auto) operator[](size_t i) const { return it[static_cast<difference>(i)]; }
    decltype(auto) operator*() const { return *it; }
    cursor operator+(size_t n) const { return {it + static_cast<difference>(n)}; }
    cursor& operator+=(size_t n) {
        it += static_cast<difference>(n);
        return *this;
    }
};

template <class T>
T* base(T* p) noexcept {
    return p;
}
template <class It>
It base(const cursor<It>& c) {
    return c.it;
}

template <class V>
struct element;
template <class T>
struct element<T*> : std::type_identity<T> {};
template <class It>
struct element<cursor<It>> : std::type_identity<std::iter_value_t<It>> {};

// Every call of a helper of this namespace is written detail::name(...). An unqualified call
// with an argument of a user's type would also look the name up in the user's namespaces and
// could pick a function found there.

// Exchange and move through the iterator's own customisation points, so that proxy references
// and types with their own swap work.
template <class V>
LAMINAR_ALWAYS_INLINE void swap_elements(const V& v, size_t i, size_t j) {
    std::ranges::iter_swap(detail::base(v + i), detail::base(v + j));
}

// v[i] as an rvalue to move from.
template <class V>
LAMINAR_ALWAYS_INLINE decltype(auto) take(const V& v, size_t i) {
    return std::ranges::iter_move(detail::base(v + i));
}

// A select that is returned by value. For a two-word element this form, unlike a conditional
// expression assigned in place, lets the compiler keep both words in registers.
//
// Masked asks for code without a branch even where the target has no conditional move for T. That
// is the case of float and double on x86-64: GCC compiles the plain form to a jump, which merging
// random runs mispredicts every other time (2.5x slower merges on Zen 3). Combining the bit
// patterns in integer registers avoids it. Other compilers and targets keep the plain form.
template <bool Masked, class T>
LAMINAR_ALWAYS_INLINE T select(bool c, const T& a, const T& b) {
#if defined(__x86_64__) && defined(__GNUC__) && !defined(__clang__)
    if constexpr (Masked && std::is_floating_point_v<T> && (sizeof(T) == 4 || sizeof(T) == 8)) {
        using Bits = std::conditional_t<sizeof(T) == 4, std::uint32_t, std::uint64_t>;
        const Bits x = std::bit_cast<Bits>(a), y = std::bit_cast<Bits>(b), mask = Bits{0} - Bits{c};
        return std::bit_cast<T>(y ^ ((x ^ y) & mask));
    }
#endif
    return c ? a : b;
}

// "x must not directly follow y" in a weakly monotone run of the given direction.
template <bool Desc, class Less, class X, class Y>
LAMINAR_ALWAYS_INLINE bool breaks(Less& less, const X& x, const Y& y) {
    if constexpr (Desc)
        return less(y, x);
    else
        return less(x, y);
}

// First t in [0, n) for which pred(t) is false, n if there is none, for a predicate that is true
// on a prefix. A bounded loop: unlike std::partition_point it terminates and stays in range for
// any predicate (§9.2.2).
template <class Pred>
LAMINAR_ALWAYS_INLINE size_t partition_point(size_t n, Pred pred) {
    size_t lo = 0;
    while (lo < n) {
        const size_t mid = lo + (n - lo) / 2;
        if (pred(mid))
            lo = mid + 1;
        else
            n = mid;
    }
    return lo;
}

// Galloping searches in a sorted v[b..e): exponential probes from one end, then a binary search
// between the last two probes. O(lg d) comparisons for an answer at distance d.

// First index whose element is greater than z.
template <class V, class Z, class Less>
LAMINAR_ALWAYS_INLINE size_t gallop_first_gt(const V& v, size_t b, size_t e, const Z& z, Less& less,
                                             size_t stride = gallop_stride) {
    while (e - b >= stride && !less(z, v[b + stride - 1])) {
        b += stride;
        stride *= 2;
    }
    return b + detail::partition_point(std::min(stride - 1, e - b), [&](size_t t) { return !less(z, v[b + t]); });
}

// First index whose element is not less than z.
template <class V, class Z, class Less>
LAMINAR_ALWAYS_INLINE size_t gallop_first_ge(const V& v, size_t b, size_t e, const Z& z, Less& less,
                                             size_t stride = gallop_stride) {
    while (e - b >= stride && less(v[b + stride - 1], z)) {
        b += stride;
        stride *= 2;
    }
    return b + detail::partition_point(std::min(stride - 1, e - b), [&](size_t t) { return less(v[b + t], z); });
}

// Start of the longest suffix whose elements are all greater than z.
template <class V, class Z, class Less>
LAMINAR_ALWAYS_INLINE size_t gallop_suffix_gt(const V& v, size_t b, size_t e, const Z& z, Less& less,
                                              size_t stride = gallop_stride) {
    while (e - b >= stride && less(z, v[e - stride])) {
        e -= stride;
        stride *= 2;
    }
    const size_t len = std::min(stride - 1, e - b), from = e - len;
    return from + detail::partition_point(len, [&](size_t t) { return !less(z, v[from + t]); });
}

// Start of the longest suffix whose elements are all not less than z.
template <class V, class Z, class Less>
LAMINAR_ALWAYS_INLINE size_t gallop_suffix_ge(const V& v, size_t b, size_t e, const Z& z, Less& less,
                                              size_t stride = gallop_stride) {
    while (e - b >= stride && !less(v[e - stride], z)) {
        e -= stride;
        stride *= 2;
    }
    const size_t len = std::min(stride - 1, e - b), from = e - len;
    return from + detail::partition_point(len, [&](size_t t) { return less(v[from + t], z); });
}

// Co-rank of output position h (spec §8.3): the number of left elements among the first h outputs
// of merging left[0..nl) with right[0..nr), searched in [lo, hi]. Ties go to the left run.
template <class L, class R, class Less>
LAMINAR_ALWAYS_INLINE size_t corank(const L& left, const R& right, size_t h, size_t lo, size_t hi, Less& less) {
    return lo +
           detail::partition_point(hi - lo, [&](size_t t) { return !less(right[h - (lo + t) - 1], left[lo + t]); });
}

// ---- pivot selection (spec §5.2) ----------------------------------------------------------------

template <class V, class Less>
LAMINAR_ALWAYS_INLINE size_t med3(const V& v, size_t a, size_t b, size_t c, Less& less) {
    if (a == b || a == c) return a;
    if (b == c) return b;
    const bool ab = less(v[a], v[b]), bc = less(v[b], v[c]), ac = less(v[a], v[c]);
    // Two assignments in a row, not one nested conditional expression: GCC moves the third
    // comparison into an arm of the latter, behind a branch that random samples mispredict.
    size_t median = a;
    if (ab == ac) median = c;
    if (ab == bc) median = b;
    return median;
}

// Median of three pseudomedians of height h - 1: 3^h samples, drawn with replacement.
template <class V, class Less>
size_t pseudomedian(const V& v, size_t n, unsigned h, Rng& rng, Less& less) {
    if (h == 1) {
        if (n < (size_t{1} << 16)) [[likely]] {
            // Three independent positions from disjoint 21-bit fields of one draw.
            const u64 x = rng.next(), mask = (u64{1} << 21) - 1;
            return detail::med3(v, static_cast<size_t>(((x >> 43) * n) >> 21),
                                static_cast<size_t>((((x >> 22) & mask) * n) >> 21),
                                static_cast<size_t>((((x >> 1) & mask) * n) >> 21), less);
        }
        const size_t a = rng.below(n), b = rng.below(n), c = rng.below(n);
        return detail::med3(v, a, b, c, less);
    }
    const size_t a = detail::pseudomedian(v, n, h - 1, rng, less);
    const size_t b = detail::pseudomedian(v, n, h - 1, rng, less);
    const size_t c = detail::pseudomedian(v, n, h - 1, rng, less);
    return detail::med3(v, a, b, c, less);
}

// Largest n served by 3^1 .. 3^7 samples: BETA * (77, 425, 2589, 16647, 109893, 734368, 4934787).
inline constexpr u64 h_table[] = {154, 850, 5178, 33294, 219786, 1468736, 9869574};

constexpr unsigned sample_height(u64 n) noexcept {
    unsigned h = 1;
    for (const u64 t : h_table) {
        if (n <= t) return h;
        ++h;
    }
    for (u64 t = h_table[6];;) {  // beyond the table every threshold is the previous one times 27/4
        if (t > ~u64{0} / 27) return h;
        t = t / 4 * 27;
        if (n <= t) return h;
        ++h;
    }
}

// =================================================================================================
// Fast path: trivially copyable elements of at most 16 bytes behind raw pointers (spec §§4-8).
// =================================================================================================

// ---- sorting networks (spec §4.1, §4.2) ---------------------------------------------------------

// The network listings below are the verbatim output of `verify/verify_networks.py --emit-cpp`
// (`make test-cpp` diffs them against the generator).
// clang-format off
// >>> networks
// GENERATED by verify_networks.py --emit-cpp ; every network exhaustively verified (0-1 principle).
// CE(a,b): after the call x##a <= x##b.  Layers are separated by blank comments.
#define LAMINAR_NET_2(CE) \
    CE(0,1)

#define LAMINAR_NET_3(CE) \
    CE(0,2) \
    CE(0,1) \
    CE(1,2)

#define LAMINAR_NET_4(CE) \
    CE(0,2) CE(1,3) \
    CE(0,1) CE(2,3) \
    CE(1,2)

#define LAMINAR_NET_5(CE) \
    CE(0,3) CE(1,4) \
    CE(0,2) CE(1,3) \
    CE(0,1) CE(2,4) \
    CE(1,2) CE(3,4) \
    CE(2,3)

#define LAMINAR_NET_6(CE) \
    CE(0,5) CE(1,3) CE(2,4) \
    CE(1,2) CE(3,4) \
    CE(0,3) CE(2,5) \
    CE(0,1) CE(2,3) CE(4,5) \
    CE(1,2) CE(3,4)

#define LAMINAR_NET_7(CE) \
    CE(0,6) CE(2,3) CE(4,5) \
    CE(0,2) CE(1,4) CE(3,6) \
    CE(0,1) CE(2,5) CE(3,4) \
    CE(1,2) CE(4,6) \
    CE(2,3) CE(4,5) \
    CE(1,2) CE(3,4) CE(5,6)

#define LAMINAR_NET_8(CE) \
    CE(0,2) CE(1,3) CE(4,6) CE(5,7) \
    CE(0,4) CE(1,5) CE(2,6) CE(3,7) \
    CE(0,1) CE(2,3) CE(4,5) CE(6,7) \
    CE(2,4) CE(3,5) \
    CE(1,4) CE(3,6) \
    CE(1,2) CE(3,4) CE(5,6)

#define LAMINAR_NET_9(CE) \
    CE(0,3) CE(1,7) CE(2,5) CE(4,8) \
    CE(0,7) CE(2,4) CE(3,8) CE(5,6) \
    CE(0,2) CE(1,3) CE(4,5) CE(7,8) \
    CE(1,4) CE(3,6) CE(5,7) \
    CE(0,1) CE(2,4) CE(3,5) CE(6,8) \
    CE(2,3) CE(4,5) CE(6,7) \
    CE(1,2) CE(3,4) CE(5,6)

#define LAMINAR_NET_10(CE) \
    CE(0,8) CE(1,9) CE(2,7) CE(3,5) CE(4,6) \
    CE(0,2) CE(1,4) CE(5,8) CE(7,9) \
    CE(0,3) CE(2,4) CE(5,7) CE(6,9) \
    CE(0,1) CE(3,6) CE(8,9) \
    CE(1,5) CE(2,3) CE(4,8) CE(6,7) \
    CE(1,2) CE(3,5) CE(4,6) CE(7,8) \
    CE(2,3) CE(4,5) CE(6,7) \
    CE(3,4) CE(5,6)

#define LAMINAR_NET_11(CE) \
    CE(0,9) CE(1,6) CE(2,4) CE(3,7) CE(5,8) \
    CE(0,1) CE(3,5) CE(4,10) CE(6,9) CE(7,8) \
    CE(1,3) CE(2,5) CE(4,7) CE(8,10) \
    CE(0,4) CE(1,2) CE(3,7) CE(5,9) CE(6,8) \
    CE(0,1) CE(2,6) CE(4,5) CE(7,8) CE(9,10) \
    CE(2,4) CE(3,6) CE(5,7) CE(8,9) \
    CE(1,2) CE(3,4) CE(5,6) CE(7,8) \
    CE(2,3) CE(4,5) CE(6,7)

#define LAMINAR_NET_12(CE) \
    CE(0,8) CE(1,7) CE(2,6) CE(3,11) CE(4,10) CE(5,9) \
    CE(0,1) CE(2,5) CE(3,4) CE(6,9) CE(7,8) CE(10,11) \
    CE(0,2) CE(1,6) CE(5,10) CE(9,11) \
    CE(0,3) CE(1,2) CE(4,6) CE(5,7) CE(8,11) CE(9,10) \
    CE(1,4) CE(3,5) CE(6,8) CE(7,10) \
    CE(1,3) CE(2,5) CE(6,9) CE(8,10) \
    CE(2,3) CE(4,5) CE(6,7) CE(8,9) \
    CE(4,6) CE(5,7) \
    CE(3,4) CE(5,6) CE(7,8)

#define LAMINAR_NET_13(CE) \
    CE(0,12) CE(1,10) CE(2,9) CE(3,7) CE(5,11) CE(6,8) \
    CE(1,6) CE(2,3) CE(4,11) CE(7,9) CE(8,10) \
    CE(0,4) CE(1,2) CE(3,6) CE(7,8) CE(9,10) CE(11,12) \
    CE(4,6) CE(5,9) CE(8,11) CE(10,12) \
    CE(0,5) CE(3,8) CE(4,7) CE(6,11) CE(9,10) \
    CE(0,1) CE(2,5) CE(6,9) CE(7,8) CE(10,11) \
    CE(1,3) CE(2,4) CE(5,6) CE(9,10) \
    CE(1,2) CE(3,4) CE(5,7) CE(6,8) \
    CE(2,3) CE(4,5) CE(6,7) CE(8,9) \
    CE(3,4) CE(5,6)

#define LAMINAR_NET_14(CE) \
    CE(0,1) CE(2,3) CE(4,5) CE(6,7) CE(8,9) CE(10,11) CE(12,13) \
    CE(0,2) CE(1,3) CE(4,8) CE(5,9) CE(10,12) CE(11,13) \
    CE(0,4) CE(1,2) CE(3,7) CE(5,8) CE(6,10) CE(9,13) CE(11,12) \
    CE(0,6) CE(1,5) CE(3,9) CE(4,10) CE(7,13) CE(8,12) \
    CE(2,10) CE(3,11) CE(4,6) CE(7,9) \
    CE(1,3) CE(2,8) CE(5,11) CE(6,7) CE(10,12) \
    CE(1,4) CE(2,6) CE(3,5) CE(7,11) CE(8,10) CE(9,12) \
    CE(2,4) CE(3,6) CE(5,8) CE(7,10) CE(9,11) \
    CE(3,4) CE(5,6) CE(7,8) CE(9,10) \
    CE(6,7)

#define LAMINAR_NET_15(CE) \
    CE(1,2) CE(3,10) CE(4,14) CE(5,8) CE(6,13) CE(7,12) CE(9,11) \
    CE(0,14) CE(1,5) CE(2,8) CE(3,7) CE(6,9) CE(10,12) CE(11,13) \
    CE(0,7) CE(1,6) CE(2,9) CE(4,10) CE(5,11) CE(8,13) CE(12,14) \
    CE(0,6) CE(2,4) CE(3,5) CE(7,11) CE(8,10) CE(9,12) CE(13,14) \
    CE(0,3) CE(1,2) CE(4,7) CE(5,9) CE(6,8) CE(10,11) CE(12,13) \
    CE(0,1) CE(2,3) CE(4,6) CE(7,9) CE(10,12) CE(11,13) \
    CE(1,2) CE(3,5) CE(8,10) CE(11,12) \
    CE(3,4) CE(5,6) CE(7,8) CE(9,10) \
    CE(2,3) CE(4,5) CE(6,7) CE(8,9) CE(10,11) \
    CE(5,6) CE(7,8)

#define LAMINAR_NET_16(CE) \
    CE(0,13) CE(1,12) CE(2,15) CE(3,14) CE(4,8) CE(5,6) CE(7,11) CE(9,10) \
    CE(0,5) CE(1,7) CE(2,9) CE(3,4) CE(6,13) CE(8,14) CE(10,15) CE(11,12) \
    CE(0,1) CE(2,3) CE(4,5) CE(6,8) CE(7,9) CE(10,11) CE(12,13) CE(14,15) \
    CE(0,2) CE(1,3) CE(4,10) CE(5,11) CE(6,7) CE(8,9) CE(12,14) CE(13,15) \
    CE(1,2) CE(3,12) CE(4,6) CE(5,7) CE(8,10) CE(9,11) CE(13,14) \
    CE(1,4) CE(2,6) CE(5,8) CE(7,10) CE(9,13) CE(11,14) \
    CE(2,4) CE(3,6) CE(9,12) CE(11,13) \
    CE(3,5) CE(6,8) CE(7,9) CE(10,12) \
    CE(3,4) CE(5,6) CE(7,8) CE(9,10) CE(11,12) \
    CE(6,7) CE(8,9)
// <<< networks

// The elements of a network live in N scalars x0 .. x(N-1), which are loaded and stored one by one:
//   * A local array filled and emptied by std::memcpy stays in memory with GCC on x86-64, which
//     copies it in 16-byte vectors. Each vector load of the result spans two elements that the
//     network has just written one by one; a CPU cannot forward that from its store buffer and
//     waits until both stores have reached the cache. On Zen 3 an 8-element network took 2.4 times
//     as long.
//   * With an array, GCC compiles the selects of a comparator it cannot inline to branches.
#define LAMINAR_DETAIL_EACH_2(F) F(0) F(1)
#define LAMINAR_DETAIL_EACH_3(F) LAMINAR_DETAIL_EACH_2(F) F(2)
#define LAMINAR_DETAIL_EACH_4(F) LAMINAR_DETAIL_EACH_3(F) F(3)
#define LAMINAR_DETAIL_EACH_5(F) LAMINAR_DETAIL_EACH_4(F) F(4)
#define LAMINAR_DETAIL_EACH_6(F) LAMINAR_DETAIL_EACH_5(F) F(5)
#define LAMINAR_DETAIL_EACH_7(F) LAMINAR_DETAIL_EACH_6(F) F(6)
#define LAMINAR_DETAIL_EACH_8(F) LAMINAR_DETAIL_EACH_7(F) F(7)
#define LAMINAR_DETAIL_EACH_9(F) LAMINAR_DETAIL_EACH_8(F) F(8)
#define LAMINAR_DETAIL_EACH_10(F) LAMINAR_DETAIL_EACH_9(F) F(9)
#define LAMINAR_DETAIL_EACH_11(F) LAMINAR_DETAIL_EACH_10(F) F(10)
#define LAMINAR_DETAIL_EACH_12(F) LAMINAR_DETAIL_EACH_11(F) F(11)
#define LAMINAR_DETAIL_EACH_13(F) LAMINAR_DETAIL_EACH_12(F) F(12)
#define LAMINAR_DETAIL_EACH_14(F) LAMINAR_DETAIL_EACH_13(F) F(13)
#define LAMINAR_DETAIL_EACH_15(F) LAMINAR_DETAIL_EACH_14(F) F(14)
#define LAMINAR_DETAIL_EACH_16(F) LAMINAR_DETAIL_EACH_15(F) F(15)
#define LAMINAR_DETAIL_LOAD(i) T x##i = src[i];
#define LAMINAR_DETAIL_STORE(i) dst[i] = std::as_const(x##i);

// Compare-exchange. Both selects share one condition, so the pair is always a permutation of its
// inputs (two independent min/max selects would duplicate one of -0.0 / +0.0), and both compile
// to conditional moves.
#define LAMINAR_DETAIL_CE(i, j)                 \
    {                                           \
        const bool c_ = less(x##j, x##i);       \
        const T lo_ = c_ ? x##j : x##i;         \
        const T hi_ = c_ ? x##i : x##j;         \
        x##i = lo_;                             \
        x##j = hi_;                             \
    }

// One straight-line function per size. The network runs on local copies that the compiler keeps
// in registers and writes back only on success, so a throwing comparator leaves `dst` untouched.
#define LAMINAR_DETAIL_NET(N)                                                \
    template <class T, class Less>                                           \
    LAMINAR_ALWAYS_INLINE void net##N(const T* src, T* dst, Less& less) {    \
        LAMINAR_DETAIL_EACH_##N(LAMINAR_DETAIL_LOAD)                         \
        LAMINAR_NET_##N(LAMINAR_DETAIL_CE)                                   \
        LAMINAR_DETAIL_EACH_##N(LAMINAR_DETAIL_STORE)                        \
    }
// clang-format on
LAMINAR_DETAIL_NET(2)
LAMINAR_DETAIL_NET(3)
LAMINAR_DETAIL_NET(4)
LAMINAR_DETAIL_NET(5)
LAMINAR_DETAIL_NET(6)
LAMINAR_DETAIL_NET(7)
LAMINAR_DETAIL_NET(8)
LAMINAR_DETAIL_NET(9)
LAMINAR_DETAIL_NET(10)
LAMINAR_DETAIL_NET(11)
LAMINAR_DETAIL_NET(12)
LAMINAR_DETAIL_NET(13)
LAMINAR_DETAIL_NET(14)
LAMINAR_DETAIL_NET(15)
LAMINAR_DETAIL_NET(16)
#undef LAMINAR_DETAIL_NET
#undef LAMINAR_DETAIL_CE
#undef LAMINAR_DETAIL_LOAD
#undef LAMINAR_DETAIL_STORE
#undef LAMINAR_DETAIL_EACH_2
#undef LAMINAR_DETAIL_EACH_3
#undef LAMINAR_DETAIL_EACH_4
#undef LAMINAR_DETAIL_EACH_5
#undef LAMINAR_DETAIL_EACH_6
#undef LAMINAR_DETAIL_EACH_7
#undef LAMINAR_DETAIL_EACH_8
#undef LAMINAR_DETAIL_EACH_9
#undef LAMINAR_DETAIL_EACH_10
#undef LAMINAR_DETAIL_EACH_11
#undef LAMINAR_DETAIL_EACH_12
#undef LAMINAR_DETAIL_EACH_13
#undef LAMINAR_DETAIL_EACH_14
#undef LAMINAR_DETAIL_EACH_15
#undef LAMINAR_DETAIL_EACH_16

// Sorts src[0..n) into dst[0..n), n <= 16; src == dst is allowed. Deliberately out of line: every
// kernel calls this one copy of the fifteen networks.
template <class T, class Less>
LAMINAR_NOINLINE void net_sort(const T* src, T* dst, size_t n, Less& less) {
    switch (n) {
        case 0: return;
        case 1: dst[0] = src[0]; return;
        case 2: detail::net2(src, dst, less); return;
        case 3: detail::net3(src, dst, less); return;
        case 4: detail::net4(src, dst, less); return;
        case 5: detail::net5(src, dst, less); return;
        case 6: detail::net6(src, dst, less); return;
        case 7: detail::net7(src, dst, less); return;
        case 8: detail::net8(src, dst, less); return;
        case 9: detail::net9(src, dst, less); return;
        case 10: detail::net10(src, dst, less); return;
        case 11: detail::net11(src, dst, less); return;
        case 12: detail::net12(src, dst, less); return;
        case 13: detail::net13(src, dst, less); return;
        case 14: detail::net14(src, dst, less); return;
        case 15: detail::net15(src, dst, less); return;
        default: detail::net16(src, dst, less); return;
    }
}

// ---- hybrid kernels (spec §4.3, §4.4) -----------------------------------------------------------

// Bidirectional merge of the sorted halves src[0..h) and src[h..n), h = floor(n/2), into dst: a
// front chain emits the smallest remaining element and an independent back chain the largest.
//
// Both chains have emitted t elements before step t, so each keeps one cursor, its position in the
// left half, and derives the position in the right half from it and t. That halves the comparison
// results a step has to turn into integers, and the cursors it keeps in registers: GCC on x86-64
// compiles the loop to 22 instructions per step, against 31 with two pointers per chain.
template <class T>
class Bimerge {
public:
    Bimerge(const T* src, size_t h, size_t n, T* dst) noexcept : src_(src), dst_(dst), h_(h), n_(n), l_(0), le_(h) {}

    size_t steps() const noexcept { return h_; }

    // Writes dst[t] and dst[n - 1 - t], for t = 0, 1, .., steps() - 1 in this order. Every read is
    // in bounds for any comparator outcome, because l <= t and le >= h - t.
    template <class Less>
    LAMINAR_ALWAYS_INLINE void step(size_t t, Less& less) {
        const T &x = src_[l_], &y = src_[h_ + t - l_];
        const bool c = less(y, x);
        dst_[t] = c ? y : x;
        l_ += !c;
        const T &p = src_[le_ - 1], &q = src_[h_ + n_ - 1 - t - le_];
        const bool d = less(q, p);
        dst_[n_ - 1 - t] = d ? p : q;
        le_ -= d;
    }

    // Places the middle element of an odd n, then checks that the cursors met in the left half,
    // which is when they met in the right half too. They always do under a strict weak order; if
    // they did not, dst holds duplicates and is restored from src, which keeps it a permutation
    // (§9.2.2).
    LAMINAR_ALWAYS_INLINE void finish() noexcept {
        if (n_ & 1) {
            const bool left = l_ < le_;
            dst_[h_] = src_[left ? l_ : 2 * h_ - l_];
            l_ += left;
        }
        if (l_ != le_) [[unlikely]]
            std::memcpy(dst_, src_, n_ * sizeof(T));
    }

private:
    const T* src_;
    T* dst_;
    size_t h_, n_;
    size_t l_;   // front cursor: the next left element to read
    size_t le_;  // back cursor, one past the next left element to read
};

template <class T, class Less>
LAMINAR_ALWAYS_INLINE void bimerge(const T* src, size_t h, size_t n, T* dst, Less& less) {
    Bimerge<T> m(src, h, n, dst);
    for (size_t t = 0; t != m.steps(); ++t) m.step(t, less);
    m.finish();
}

// Two bimerges interleaved, for twice the instruction-level parallelism. b is as long as a or takes
// one step more.
template <class T, class Less>
LAMINAR_ALWAYS_INLINE void bimerge_pair(Bimerge<T> a, Bimerge<T> b, Less& less) {
    for (size_t t = 0; t != a.steps(); ++t) {
        a.step(t, less);
        b.step(t, less);
    }
    if (b.steps() != a.steps()) b.step(a.steps(), less);
    a.finish();
    b.finish();
}

// True if v[0..n), n >= 1, is sorted. Stops at the first block of eight pairs with an inversion.
template <class T, class Less>
LAMINAR_ALWAYS_INLINE bool leaf_is_sorted(const T* v, size_t n, Less& less) {
    size_t i = 1;
    for (; n - i >= 8; i += 8) {
        bool inverted = false;
        for (size_t t = 0; t < 8; ++t) inverted |= static_cast<bool>(less(v[i + t], v[i + t - 1]));
        if (inverted) return false;
    }
    while (i != n && !less(v[i], v[i - 1])) ++i;
    return i == n;
}

// Sorts v[0..n), n <= LeafMax, where LeafMax is 32 or 64.
template <size_t LeafMax, class T, class Less>
LAMINAR_NOINLINE void small_sort(T* v, size_t n, Less& less) {
    if (n <= net_max) {
        detail::net_sort(v, v, n, less);
        return;
    }
    if constexpr (LeafMax > 32) {
        if (n > 32) {
            // Four networks, two interleaved bimerges, one final bimerge -- after a sorted check,
            // because leaves of equal keys are common and a network is oblivious to them.
            if (detail::leaf_is_sorted(v, n, less)) return;
            T quarters[64], halves[64];
            const size_t n1 = n / 2, n2 = n - n1, h1 = n1 / 2, h2 = n2 / 2;
            detail::net_sort(v, quarters, h1, less);
            detail::net_sort(v + h1, quarters + h1, n1 - h1, less);
            detail::net_sort(v + n1, quarters + n1, h2, less);
            detail::net_sort(v + n1 + h2, quarters + n1 + h2, n2 - h2, less);
            detail::bimerge_pair(Bimerge<T>(quarters, h1, n1, halves), Bimerge<T>(quarters + n1, h2, n2, halves + n1),
                                 less);
            scope_guard restore{[&] { std::memcpy(v, halves, n * sizeof(T)); }};
            detail::bimerge(halves, n1, n, v, less);
            restore.dismiss();
            return;
        }
    }
    T buf[32];
    const size_t h = n / 2;
    detail::net_sort(v, buf, h, less);
    detail::net_sort(v + h, buf + h, n - h, less);
    scope_guard restore{[&] { std::memcpy(v, buf, n * sizeof(T)); }};
    detail::bimerge(buf, h, n, v, less);
    restore.dismiss();
}

// ---- partition and heapsort (spec §5.3, §5.5) ---------------------------------------------------

// Cyclic Lomuto: rearranges v[0..n) so that `pred` holds exactly on v[0..k) and returns k. One
// predicate call, two unconditional stores and one add per element; no data-dependent branch.
// Before each step: pred holds on v[0..lt), fails on v[lt..gap), `gap` is a hole, the rest is
// unread, and `tmp` holds the missing element.
template <class T, class Pred>
LAMINAR_ALWAYS_INLINE size_t partition(T* v, size_t n, Pred pred) {
    if (n == 0) return 0;
    const T tmp = v[0];
    size_t gap = 0, lt = 0, r = 1;
    scope_guard restore{[&] { v[gap] = tmp; }};
    for (; n - r >= 2; r += 2) {  // unrolled twice
        const T x0 = v[r];
        const bool c0 = pred(x0);
        v[gap] = std::as_const(v[lt]);
        v[lt] = x0;
        lt += c0;
        gap = r;  // the hole is v[r] while the second predicate runs: keeps the guard exact
        const T x1 = v[r + 1];
        const bool c1 = pred(x1);
        v[r] = std::as_const(v[lt]);
        v[lt] = x1;
        lt += c1;
        gap = r + 1;
    }
    for (; r != n; ++r) {
        const T x = v[r];
        const bool c = pred(x);
        v[gap] = std::as_const(v[lt]);
        v[lt] = x;
        gap = r;
        lt += c;
    }
    const bool c = pred(tmp);
    restore.dismiss();
    v[gap] = std::as_const(v[lt]);
    v[lt] = tmp;
    return lt + c;
}

template <class T, class Less>
LAMINAR_NOINLINE void heapsort(T* v, size_t n, Less& less) {
    const auto sift = [&](size_t i, size_t m) {
        const T x = v[i];
        scope_guard place{[&] { v[i] = x; }};
        for (;;) {
            size_t c = 2 * i + 1;
            if (c >= m) break;
            if (c + 1 < m && less(v[c], v[c + 1])) ++c;
            if (!less(x, v[c])) break;
            v[i] = std::as_const(v[c]);
            i = c;
        }
    };
    for (size_t i = n / 2; i-- > 0;) sift(i, n);
    for (size_t m = n; m-- > 1;) {
        std::swap(v[0], v[m]);
        sift(0, m);
    }
}

// ---- merges (spec §8.3 - §8.5) ------------------------------------------------------------------

// All merges below take the shorter run in `buf` and write the result over the array. Each keeps
// the invariant "the unwritten hole in the array is exactly as wide as what is left in buf", so
// its guard can always restore a permutation by copying the rest of buf into the hole.
//
// The kernels are out of line, each with a register allocation of its own. Inlined into the driver
// they are part of one function of 3000 instructions, where unrelated code decides which chain
// cursors GCC spills on x86-64 (up to 14% of a sort that merges, on Zen 3).
template <class T, class Less, bool Gallop, size_t Chains, size_t SparseRatio>
struct fast_merges {
    static_assert(Chains >= 1 && Chains <= 8);

    // -- lookahead steps: both heads (x from the left run, y from the right) live in registers, and
    //    both successors are loaded before the comparison resolves. Ties take the left element.
    //    The interleaved chains merge runs of similar length, whose outcomes are unpredictable, and
    //    ask for masked selects. A single chain also gets the lopsided merges, up to SparseRatio to
    //    one, where a predicted branch, if the compiler makes one, is the faster form.

    template <bool Masked>
    LAMINAR_ALWAYS_INLINE static void forward_step(T* a, const T* left, size_t& l, size_t& r, size_t& out, T& x, T& y,
                                                   Less& less) {
        const T xn = left[l + 1], yn = a[r + 1];
        const bool c = less(y, x);
        a[out++] = detail::select<Masked>(c, y, x);
        x = detail::select<Masked>(c, x, xn);
        y = detail::select<Masked>(c, yn, y);
        r += c;
        l += !c;
    }

    template <bool Masked>
    LAMINAR_ALWAYS_INLINE static void backward_step(T* a, const T* right, size_t& l, size_t& r, size_t& out, T& x, T& y,
                                                    Less& less) {
        const T xn = a[l - 2], yn = right[r - 2];
        const bool c = less(y, x);
        a[--out] = detail::select<Masked>(c, x, y);
        x = detail::select<Masked>(c, xn, x);
        y = detail::select<Masked>(c, y, yn);
        l -= c;
        r -= !c;
    }

    // -- galloping escapes: emit, in one block copy, everything one side can output before the
    //    head of the other side.

    LAMINAR_ALWAYS_INLINE static void emit_left_run(T* a, const T* left, size_t& l, size_t le, size_t r, size_t& out,
                                                    Less& less) {
        const size_t q = detail::gallop_first_gt(left, l, le, a[r], less);
        std::memcpy(a + out, left + l, (q - l) * sizeof(T));
        out += q - l;
        l = q;
    }

    LAMINAR_ALWAYS_INLINE static void emit_right_run(T* a, const T* left, size_t l, size_t& r, size_t re, size_t& out,
                                                     Less& less) {
        const size_t q = detail::gallop_first_ge(a, r, re, left[l], less);
        std::memmove(a + out, a + r, (q - r) * sizeof(T));
        out += q - r;
        r = q;
    }

    LAMINAR_ALWAYS_INLINE static void emit_left_tail(T* a, const T* right, size_t l0, size_t& l, size_t r, size_t& out,
                                                     Less& less) {
        const size_t p = detail::gallop_suffix_gt(a, l0, l, right[r - 1], less);
        out -= l - p;
        std::memmove(a + out, a + p, (l - p) * sizeof(T));
        l = p;
    }

    LAMINAR_ALWAYS_INLINE static void emit_right_tail(T* a, const T* right, size_t l, size_t r0, size_t& r, size_t& out,
                                                      Less& less) {
        const size_t p = detail::gallop_suffix_ge(right, r0, r, a[l - 1], less);
        out -= r - p;
        std::memcpy(a + out, right + p, (r - p) * sizeof(T));
        r = p;
    }

    // -- single chains

    // Merges left[l..le) with a[r..re) into a[out..re), where out + (le - l) == r.
    LAMINAR_NOINLINE static void chain_forward(T* a, const T* left, size_t l, size_t le, size_t r, size_t re,
                                               size_t out, Less& less) {
        scope_guard finish{[&] { std::memcpy(a + out, left + l, (le - l) * sizeof(T)); }};
        size_t streak = 0;
        for (;;) {
            const size_t rem = std::min(le - l, re - r);
            if (rem < 2) break;
            const size_t steps = Gallop ? std::min(rem - 1, gallop_dense) : rem - 1;
            const size_t l0 = l, r0 = r;
            T x = left[l], y = a[r];
            for (size_t t = steps; t != 0; --t) forward_step<false>(a, left, l, r, out, x, y, less);
            if constexpr (Gallop) {
                streak = (l == l0 || r == r0) ? streak + steps : 0;
                if (streak >= gallop_dense) [[unlikely]] {
                    streak = 0;
                    if (r == r0)
                        emit_left_run(a, left, l, le, r, out, less);
                    else
                        emit_right_run(a, left, l, r, re, out, less);
                }
            }
        }
        if (l == le || r == re) return;
        if constexpr (Gallop) {
            // One side is down to its last element: find its place by searching the other side.
            if (le - l == 1) {
                const T x = left[l];
                emit_right_run(a, left, l, r, re, out, less);
                a[out++] = x;
                l = le;
            } else {
                const T y = a[r];
                emit_left_run(a, left, l, le, r, out, less);
                a[out++] = y;
                r = re;
            }
        } else {
            while (l != le && r != re) {
                const bool c = less(a[r], left[l]);
                a[out++] = c ? a[r] : left[l];
                r += c;
                l += !c;
            }
        }
    }

    // Merges a[l0..l) with right[r0..r) into a[l0..out) from the back, where l + (r - r0) == out.
    LAMINAR_NOINLINE static void chain_backward(T* a, const T* right, size_t l0, size_t l, size_t r0, size_t r,
                                                size_t out, Less& less) {
        scope_guard finish{[&] { std::memcpy(a + (out - (r - r0)), right + r0, (r - r0) * sizeof(T)); }};
        size_t streak = 0;
        for (;;) {
            const size_t rem = std::min(l - l0, r - r0);
            if (rem < 2) break;
            const size_t steps = Gallop ? std::min(rem - 1, gallop_dense) : rem - 1;
            const size_t l1 = l, r1 = r;
            T x = a[l - 1], y = right[r - 1];
            for (size_t t = steps; t != 0; --t) backward_step<false>(a, right, l, r, out, x, y, less);
            if constexpr (Gallop) {
                streak = (l == l1 || r == r1) ? streak + steps : 0;
                if (streak >= gallop_dense) [[unlikely]] {
                    streak = 0;
                    if (r == r1)
                        emit_left_tail(a, right, l0, l, r, out, less);
                    else
                        emit_right_tail(a, right, l, r0, r, out, less);
                }
            }
        }
        if (l == l0 || r == r0) return;
        if constexpr (Gallop) {
            if (r - r0 == 1) {
                const T y = right[r - 1];
                emit_left_tail(a, right, l0, l, r, out, less);
                a[--out] = y;
                r = r0;
            } else {
                const T x = a[l - 1];
                emit_right_tail(a, right, l, r0, r, out, less);
                a[--out] = x;
                l = l0;
            }
        } else {
            while (l != l0 && r != r0) {
                const bool c = less(right[r - 1], a[l - 1]);
                a[--out] = c ? a[l - 1] : right[r - 1];
                l -= c;
                r -= !c;
            }
        }
    }

    // -- lookahead merges for a shorter side below dense_min (spec §8.4): a bounds test per step
    //    beats setting up batches there. They never gallop, which costs O(1) comparisons per
    //    element over the whole sort: a run reaches dense_min after one merge.

    LAMINAR_NOINLINE static void lookahead_forward(T* a, size_t nl, size_t nr, const T* left, Less& less) {
        const size_t re = nl + nr;
        size_t l = 0, r = nl, out = 0;
        scope_guard finish{[&] { std::memcpy(a + out, left + l, (nl - l) * sizeof(T)); }};
        if (nl > 1 && nr > 1) {
            T x = left[0], y = a[r];
            while (l + 1 < nl && r + 1 < re) forward_step<false>(a, left, l, r, out, x, y, less);
        }
        while (l != nl && r != re) {
            const bool c = less(a[r], left[l]);
            a[out++] = c ? a[r] : left[l];
            r += c;
            l += !c;
        }
    }

    LAMINAR_NOINLINE static void lookahead_backward(T* a, size_t nl, size_t nr, const T* right, Less& less) {
        size_t l = nl, r = nr, out = nl + nr;
        scope_guard finish{[&] { std::memcpy(a + (out - r), right, r * sizeof(T)); }};
        if (nl > 1 && nr > 1) {
            T x = a[l - 1], y = right[r - 1];
            while (l > 1 && r > 1) backward_step<false>(a, right, l, r, out, x, y, less);
        }
        while (l != 0 && r != 0) {
            const bool c = less(right[r - 1], a[l - 1]);
            a[--out] = c ? a[l - 1] : right[r - 1];
            l -= c;
            r -= !c;
        }
    }

    // -- multi-chain co-rank merges (spec §8.3): Chains - 1 co-rank cuts split the output into
    //    equal regions that are merged by independent, interleaved lookahead chains. Only the
    //    shorter run is in scratch: each slice of the in-place run is first shifted to the far end
    //    of its region, after which a chain's write position can never pass its read position.

    static void corank_cuts(const T* left, size_t nl, const T* right, size_t nr, size_t (&ci)[Chains + 1],
                            size_t (&cj)[Chains + 1], Less& less) {
        const size_t m = nl + nr;
        ci[0] = cj[0] = 0;
        ci[Chains] = nl;
        cj[Chains] = nr;
        for (size_t p = 1; p < Chains; ++p) {
            const size_t h = m / Chains * p;
            const size_t lo = std::max(h > nr ? h - nr : 0, ci[p - 1]), hi = std::min(h - cj[p - 1], nl);
            ci[p] = detail::corank(left, right, h, lo, hi, less);
            cj[p] = h - ci[p];
        }
    }

    // `steps` interleaved steps of every chain. The pack expansion spells the chains out one by
    // one, which lets the compiler keep each chain's heads and cursors in registers.
    template <size_t... P>
    LAMINAR_ALWAYS_INLINE static void forward_batch(std::index_sequence<P...>, T* a, const T* left, size_t* l,
                                                    size_t* r, size_t* out, T* x, T* y, size_t steps, Less& less) {
        for (size_t t = steps; t != 0; --t) (forward_step<true>(a, left, l[P], r[P], out[P], x[P], y[P], less), ...);
    }

    template <size_t... P>
    LAMINAR_ALWAYS_INLINE static void backward_batch(std::index_sequence<P...>, T* a, const T* right, size_t* l,
                                                     size_t* r, size_t* out, T* x, T* y, size_t steps, Less& less) {
        for (size_t t = steps; t != 0; --t) (backward_step<true>(a, right, l[P], r[P], out[P], x[P], y[P], less), ...);
    }

    // nl <= nr; a[0..nl) has been copied to left[0..nl).
    LAMINAR_NOINLINE static void chains_forward(T* a, size_t nl, size_t nr, const T* left, Less& less) {
        size_t ci[Chains + 1], cj[Chains + 1];
        corank_cuts(left, nl, a + nl, nr, ci, cj, less);
        size_t l[Chains], le[Chains], r[Chains], re[Chains], out[Chains];
        for (size_t p = 0; p < Chains; ++p) {  // ascending: a slice never lands on an unmoved one
            const size_t len = cj[p + 1] - cj[p], from = nl + cj[p], to = ci[p + 1] + cj[p];
            if (to != from) std::memmove(a + to, a + from, len * sizeof(T));
            l[p] = ci[p];
            le[p] = ci[p + 1];
            r[p] = to;
            re[p] = to + len;
            out[p] = ci[p] + cj[p];
        }
        scope_guard finish{[&] {
            for (size_t p = 0; p < Chains; ++p) std::memcpy(a + out[p], left + l[p], (le[p] - l[p]) * sizeof(T));
        }};
        [[maybe_unused]] size_t streak[Chains] = {};
        for (;;) {
            size_t steps = ~size_t{0};
            for (size_t p = 0; p < Chains; ++p) steps = std::min({steps, le[p] - l[p], re[p] - r[p]});
            if (steps <= chain_batch_min) break;
            --steps;  // every step reads one element ahead on both sides
            if constexpr (Gallop) steps = std::min(steps, gallop_dense);
            T x[Chains], y[Chains];
            size_t l0[Chains], r0[Chains];
            for (size_t p = 0; p < Chains; ++p) {
                x[p] = left[l[p]];
                y[p] = std::as_const(a[r[p]]);
                l0[p] = l[p];
                r0[p] = r[p];
            }
            forward_batch(std::make_index_sequence<Chains>{}, a, left, l, r, out, x, y, steps, less);
            if constexpr (Gallop) {
                for (size_t p = 0; p < Chains; ++p) {
                    streak[p] = (l[p] == l0[p] || r[p] == r0[p]) ? streak[p] + steps : 0;
                    if (streak[p] < gallop_dense) [[likely]]
                        continue;
                    streak[p] = 0;
                    if (r[p] == r0[p])
                        emit_left_run(a, left, l[p], le[p], r[p], out[p], less);
                    else
                        emit_right_run(a, left, l[p], r[p], re[p], out[p], less);
                }
            }
        }
        for (size_t p = 0; p < Chains; ++p) {
            const size_t from = l[p];
            l[p] = le[p];  // from here on chain_forward's own guard covers this chain
            chain_forward(a, left, from, le[p], r[p], re[p], out[p], less);
        }
    }

    // nr < nl; a[nl..nl+nr) has been copied to right[0..nr).
    LAMINAR_NOINLINE static void chains_backward(T* a, size_t nl, size_t nr, const T* right, Less& less) {
        size_t ci[Chains + 1], cj[Chains + 1];
        corank_cuts(a, nl, right, nr, ci, cj, less);
        size_t l0[Chains], l[Chains], r0[Chains], r[Chains], out[Chains];
        for (size_t p = Chains; p-- > 0;) {  // descending, for the same reason
            const size_t len = ci[p + 1] - ci[p], from = ci[p], to = ci[p] + cj[p];
            if (to != from) std::memmove(a + to, a + from, len * sizeof(T));
            l0[p] = to;
            l[p] = to + len;
            r0[p] = cj[p];
            r[p] = cj[p + 1];
            out[p] = ci[p + 1] + cj[p + 1];
        }
        scope_guard finish{[&] {
            for (size_t p = 0; p < Chains; ++p)
                std::memcpy(a + (out[p] - (r[p] - r0[p])), right + r0[p], (r[p] - r0[p]) * sizeof(T));
        }};
        [[maybe_unused]] size_t streak[Chains] = {};
        for (;;) {
            size_t steps = ~size_t{0};
            for (size_t p = 0; p < Chains; ++p) steps = std::min({steps, l[p] - l0[p], r[p] - r0[p]});
            if (steps <= chain_batch_min) break;
            --steps;
            if constexpr (Gallop) steps = std::min(steps, gallop_dense);
            T x[Chains], y[Chains];
            size_t l1[Chains], r1[Chains];
            for (size_t p = 0; p < Chains; ++p) {
                x[p] = std::as_const(a[l[p] - 1]);
                y[p] = right[r[p] - 1];
                l1[p] = l[p];
                r1[p] = r[p];
            }
            backward_batch(std::make_index_sequence<Chains>{}, a, right, l, r, out, x, y, steps, less);
            if constexpr (Gallop) {
                for (size_t p = 0; p < Chains; ++p) {
                    streak[p] = (l[p] == l1[p] || r[p] == r1[p]) ? streak[p] + steps : 0;
                    if (streak[p] < gallop_dense) [[likely]]
                        continue;
                    streak[p] = 0;
                    if (r[p] == r1[p])
                        emit_left_tail(a, right, l0[p], l[p], r[p], out[p], less);
                    else
                        emit_right_tail(a, right, l[p], r0[p], r[p], out[p], less);
                }
            }
        }
        for (size_t p = 0; p < Chains; ++p) {
            const size_t upto = r[p];
            r[p] = r0[p];
            chain_backward(a, right, l0[p], l[p], r0[p], upto, out[p], less);
        }
    }

    // -- block-skip sparse merges (spec §8.5): one run is at least SparseRatio times shorter. The
    //    long run is moved four elements at a time for as long as a single comparison shows that a
    //    whole block passes the current short element; after sparse_blocks such blocks the gap is
    //    long enough to gallop over. While at least four short elements are pending the hole is
    //    at least four wide, so block stores never touch unread input. Without Gallop nothing
    //    is searched: the long side is skipped block by block, then element by element.

    // Short run left[0..nl) precedes the long run a[nl..nl+nr). Fills the array from the front.
    LAMINAR_NOINLINE static void sparse_left(T* a, size_t nl, size_t nr, const T* left, Less& less) {
        T* const right = a + nl;
        size_t li = 0, r = 0, streak = 0;  // pending: left[li..nl), right[r..nr); hole: a[li+r .. nl+r)
        scope_guard finish{[&] { std::memcpy(a + li + r, left + li, (nl - li) * sizeof(T)); }};
        while (nl - li > 3 && r != nr) {
            const T x = left[li];
            T* const dst = a + li;  // right[r] moves down to dst[r]
            const size_t before = r;
            size_t blocks = 0;
            bool galloped = false;
            while (nr - r >= 4 && less(right[r + 3], x)) {
                if (Gallop && blocks == sparse_blocks) {
                    const size_t q = detail::gallop_first_ge(right, r, nr, x, less);
                    std::memmove(dst + r, right + r, (q - r) * sizeof(T));
                    r = q;
                    galloped = true;
                    break;
                }
                const T t0 = right[r], t1 = right[r + 1], t2 = right[r + 2], t3 = right[r + 3];
                dst[r] = t0;
                dst[r + 1] = t1;
                dst[r + 2] = t2;
                dst[r + 3] = t3;
                r += 4;
                ++blocks;
            }
            if (!galloped && nr - r >= 3) {
                // Branch-free finish: at most three more long elements precede x.
                const T t0 = right[r], t1 = right[r + 1], t2 = right[r + 2];
                const bool c0 = less(t0, x), c1 = less(t1, x), c2 = less(t2, x);
                dst[r] = t0;
                dst[r + 1] = t1;
                dst[r + 2] = t2;
                r += size_t{c0} + size_t{c1} + size_t{c2};
            } else {
                while (r != nr && less(right[r], x)) {
                    dst[r] = std::as_const(right[r]);
                    ++r;
                }
            }
            a[li + r] = x;
            ++li;
            if constexpr (Gallop) {
                streak = r == before ? streak + 1 : 0;
                if (streak >= gallop_sparse && r != nr) [[unlikely]] {
                    // Short elements keep coming with no long one between them: gallop on the
                    // short side as well.
                    streak = 0;
                    const size_t q = detail::gallop_first_gt(left, li, nl, right[r], less);
                    std::memcpy(a + li + r, left + li, (q - li) * sizeof(T));
                    li = q;
                }
            }
        }
        while (li != nl && r != nr) {
            const T x = left[li];
            if constexpr (Gallop) {
                const size_t q = detail::gallop_first_ge(right, r, nr, x, less, 1);
                std::memmove(a + li + r, right + r, (q - r) * sizeof(T));
                r = q;
            } else {
                for (; r != nr && less(right[r], x); ++r) a[li + r] = std::as_const(right[r]);
            }
            a[li + r] = x;
            ++li;
        }
    }

    // Long run a[0..nl) precedes the short run right[0..nr). Fills the array from the back.
    LAMINAR_NOINLINE static void sparse_right(T* a, size_t nl, size_t nr, const T* right, Less& less) {
        size_t l = nl, s = nr, streak = 0;  // pending: a[0..l), right[0..s); hole: a[l .. l+s)
        scope_guard finish{[&] { std::memcpy(a + l, right, s * sizeof(T)); }};
        while (s > 3 && l != 0) {
            const T x = right[s - 1];
            const size_t before = l;
            size_t blocks = 0;
            bool galloped = false;
            while (l >= 4 && less(x, a[l - 4])) {
                if (Gallop && blocks == sparse_blocks) {
                    const size_t p = detail::gallop_suffix_gt(a, 0, l, x, less);
                    std::memmove(a + p + s, a + p, (l - p) * sizeof(T));
                    l = p;
                    galloped = true;
                    break;
                }
                const T t0 = a[l - 4], t1 = a[l - 3], t2 = a[l - 2], t3 = a[l - 1];
                a[l - 4 + s] = t0;
                a[l - 3 + s] = t1;
                a[l - 2 + s] = t2;
                a[l - 1 + s] = t3;
                l -= 4;
                ++blocks;
            }
            if (!galloped && l >= 3) {
                const T t1 = a[l - 3], t2 = a[l - 2], t3 = a[l - 1];
                const bool c1 = less(x, t1), c2 = less(x, t2), c3 = less(x, t3);
                a[l - 3 + s] = t1;
                a[l - 2 + s] = t2;
                a[l - 1 + s] = t3;
                l -= size_t{c1} + size_t{c2} + size_t{c3};
            } else {
                while (l != 0 && less(x, a[l - 1])) {
                    a[l - 1 + s] = std::as_const(a[l - 1]);
                    --l;
                }
            }
            a[l + s - 1] = x;
            --s;
            if constexpr (Gallop) {
                streak = l == before ? streak + 1 : 0;
                if (streak >= gallop_sparse && l != 0) [[unlikely]] {
                    streak = 0;
                    const size_t p = detail::gallop_suffix_ge(right, 0, s, a[l - 1], less);
                    std::memcpy(a + l + p, right + p, (s - p) * sizeof(T));
                    s = p;
                }
            }
        }
        while (s != 0 && l != 0) {
            const T x = right[s - 1];
            if constexpr (Gallop) {
                const size_t p = detail::gallop_suffix_gt(a, 0, l, x, less, 1);
                std::memmove(a + p + s, a + p, (l - p) * sizeof(T));
                l = p;
            } else {
                for (; l != 0 && less(x, a[l - 1]); --l) a[l - 1 + s] = std::as_const(a[l - 1]);
            }
            a[l + s - 1] = x;
            --s;
        }
    }

    // Merges the sorted runs a[0..nl) and a[nl..nl+nr) through buf, which has room for the
    // shorter one (spec §8.2). Every merge with a shorter side of dense_min or more can gallop:
    // with a single chain that is the galloping chain itself, run over the whole merge.
    static void merge(T* a, size_t nl, size_t nr, T* buf, Less& less) {
        if (nl <= nr) {
            std::memcpy(buf, a, nl * sizeof(T));
            if (nl <= nr / SparseRatio)
                sparse_left(a, nl, nr, buf, less);
            else if (nl < dense_min)
                lookahead_forward(a, nl, nr, buf, less);
            else if constexpr (Chains > 1)
                chains_forward(a, nl, nr, buf, less);
            else
                chain_forward(a, buf, 0, nl, nl, nl + nr, 0, less);
        } else {
            std::memcpy(buf, a + nl, nr * sizeof(T));
            if (nr <= nl / SparseRatio)
                sparse_right(a, nl, nr, buf, less);
            else if (nr < dense_min)
                lookahead_backward(a, nl, nr, buf, less);
            else if constexpr (Chains > 1)
                chains_backward(a, nl, nr, buf, less);
            else
                chain_backward(a, buf, 0, nl, 0, nr, nl + nr, less);
        }
    }
};

// ---- the fast kernel ----------------------------------------------------------------------------

template <class Cfg, class T, class Less>
struct fast_kernel {
    using config = Cfg;
    using value_type = T;
    using iterator = T*;

    static constexpr bool cheap = is_cheap_comparator<Less, T>::value;
    static constexpr size_t leaf_max = cheap ? leaf_max_cheap : leaf_max_default;
    static constexpr size_t sparse_ratio = cheap && sizeof(T) <= 8 ? sparse_ratio_cheap : sparse_ratio_default;
    static constexpr size_t stack_buffer = stack_buffer_max;
    static constexpr bool exchange_uses_scratch = true;
    // A chain keeps two heads in registers, and a two-word element doubles that: beyond 8 bytes,
    // half as many chains avoid the spills (measured on ARM64: 12-15 % faster 16-byte merges).
    // On x86 that leaves one chain for 9..16-byte elements, which merges through the galloping
    // single chain.
    static constexpr size_t chains = sizeof(T) > 8 ? std::max<size_t>(1, Cfg::merge_chains / 2) : Cfg::merge_chains;
    using merges = fast_merges<T, Less, Cfg::gallop, chains, sparse_ratio>;

    static void leaf_sort(T* v, size_t n, Less& less) { detail::small_sort<leaf_max>(v, n, less); }
    static void heapsort(T* v, size_t n, Less& less) { detail::heapsort(v, n, less); }

    // Partitions v[0..n) around v[pi] and returns the pivot's final position.
    LAMINAR_ALWAYS_INLINE static size_t split(T* v, size_t n, size_t pi, Less& less) {
        std::swap(v[0], v[pi]);
        const T p = v[0];
        const size_t lt = detail::partition(v + 1, n - 1, [&](const T& x) -> bool { return less(x, p); });
        std::swap(v[0], v[lt]);
        return lt;
    }

    // Rule A: moves the elements not greater than v[pi] to the front and returns their number.
    LAMINAR_ALWAYS_INLINE static size_t strip_equal(T* v, size_t n, size_t pi, Less& less) {
        return strip_not_greater(v, n, v[pi], less);
    }

    // Rule C: the same against a pivot that lies outside v[0..n).
    LAMINAR_ALWAYS_INLINE static size_t strip_not_greater(T* v, size_t n, const T& pivot, Less& less) {
        const T p = pivot;
        return detail::partition(v, n, [&](const T& x) -> bool { return !less(p, x); });
    }

    // Tolerant extension (spec §6.3) of the strict run a[i..j), j - i >= 8, in direction Desc.
    // Returns (w, end): the chain is a[i..w), its outliers are a[w..end).
    //
    // tail and prev mirror a[w-1] and a[w-2]. Accepts run in unrolled loops that only move w, k,
    // tail and prev; the progress bookkeeping they imply (r = 0, the `top` record, a strictly
    // higher chain end) is evaluated lazily at the next non-accept, which is equivalent because
    // r and c are only read there. The array is a permutation at every comparator call.
    template <bool Desc>
    LAMINAR_NOINLINE static std::pair<size_t, size_t> scan_chain(T* a, size_t n, size_t i, size_t j, Less& less) {
        const auto bad = [&](const T& x, const T& y)
                             LAMINAR_LAMBDA_INLINE -> bool { return detail::breaks<Desc>(less, x, y); };
        size_t w = j, k = j;  // chain a[i..w), outliers a[w..k)
        size_t top = j;       // longest chain so far
        size_t r = 0;         // rejects in a row
        size_t c = 0;         // non-accept steps since the last progress
        size_t seen = j;      // k after the last non-accept
        size_t mark = j;      // w after the last non-accept: a[mark - 1] was the chain end then
        T tail = a[w - 1], prev = a[w - 2];
        while (k < n) {
            if (k - w >= 4 && k + 4 <= n) {
                // Four accepts at once: swap a[k..k+4) with the first four outliers.
                const T x0 = a[k], x1 = a[k + 1], x2 = a[k + 2], x3 = a[k + 3];
                const bool b0 = bad(x0, tail), b1 = bad(x1, x0), b2 = bad(x2, x1), b3 = bad(x3, x2);
                const T o0 = a[w], o1 = a[w + 1], o2 = a[w + 2], o3 = a[w + 3];
                if (!(unsigned{b0} | unsigned{b1} | unsigned{b2} | unsigned{b3})) [[likely]] {
                    a[w] = x0;
                    a[w + 1] = x1;
                    a[w + 2] = x2;
                    a[w + 3] = x3;
                    a[k] = o0;
                    a[k + 1] = o1;
                    a[k + 2] = o2;
                    a[k + 3] = o3;
                    w += 4;
                    k += 4;
                    prev = x2;
                    tail = x3;
                    continue;
                }
                // Accept the m < 4 elements before the first break, branch-free.
                const bool c0 = !b0, c1 = c0 && !b1, c2 = c1 && !b2;
                a[w] = c0 ? x0 : o0;
                a[k] = c0 ? o0 : x0;
                a[w + 1] = c1 ? x1 : o1;
                a[k + 1] = c1 ? o1 : x1;
                a[w + 2] = c2 ? x2 : o2;
                a[k + 2] = c2 ? o2 : x2;
                const size_t m = size_t{c0} + size_t{c1} + size_t{c2};
                w += m;
                k += m;
                prev = std::as_const(a[w - 2]);
                tail = std::as_const(a[w - 1]);
            } else if (k > w && k + 4 <= n) {
                // One to three outliers: carry them in registers and shift the chain under them.
                const size_t g = k - w;
                const T carry[3] = {a[w], a[w + std::min<size_t>(1, g - 1)], a[w + g - 1]};
                while (k + 4 <= n) {
                    const T x0 = a[k], x1 = a[k + 1], x2 = a[k + 2], x3 = a[k + 3];
                    const bool b0 = bad(x0, tail), b1 = bad(x1, x0), b2 = bad(x2, x1), b3 = bad(x3, x2);
                    if (unsigned{b0} | unsigned{b1} | unsigned{b2} | unsigned{b3}) break;
                    a[w] = x0;
                    a[w + 1] = x1;
                    a[w + 2] = x2;
                    a[w + 3] = x3;
                    w += 4;
                    k += 4;
                    prev = x2;
                    tail = x3;
                    a[w] = carry[0];
                    a[w + std::min<size_t>(1, g - 1)] = carry[1];
                    a[w + g - 1] = carry[2];
                }
                while (k < n && !bad(a[k], tail)) {
                    const T x = a[k];
                    a[k] = std::as_const(a[w]);
                    a[w] = x;
                    ++w;
                    ++k;
                    prev = std::as_const(tail);
                    tail = x;
                }
                if (k == n) break;
            } else if (!bad(a[k], tail)) {
                const T x = a[k];
                a[k] = std::as_const(a[w]);
                a[w] = x;
                ++w;
                ++k;
                prev = std::as_const(tail);
                tail = x;
                continue;
            }

            // a[k] does not follow the chain end.
            if (k != seen) {  // accepts since the last non-accept
                r = 0;
                if (w > top) {
                    top = w;
                    c = 0;
                } else if (bad(a[mark - 1], tail)) {
                    c = 0;
                }
            }
            const T x = a[k];
            bool evict = !bad(x, prev);
            if (!evict && r != 0) {
                // Lagged pop: from the second reject in a row, peel one suspect chain end. The
                // spec's extra guard `w - i > 2` always holds here and is left out (it costs 3% on
                // 5% outliers): before the first pop w - i >= 8, and after p >= 1 pops k - w is
                // at least 2p + 1, which the stop test below allows only while w - i >= 4p + 2
                // (spec §6.3, theory L4.7).
                --w;
                tail = std::as_const(prev);
                prev = std::as_const(a[w - 2]);
                evict = !bad(x, prev);
            }
            a[w - 1] = evict ? x : tail;  // evict: x replaces the chain end, which becomes an outlier
            a[k] = evict ? tail : x;      // reject: x stays where it is
            tail = evict ? x : tail;
            r = evict ? 0 : r + 1;
            ++k;
            ++c;
            seen = k;
            mark = w;
            if (k - w > (w - i) / outlier_div || c == hard_stop) {
                // Give the trailing rejects back to the input and undo the pops they caused.
                const size_t undo = r > 1 ? r - 1 : 0;
                return {std::min(w + undo, k - r), k - r};
            }
        }
        return {w, n};
    }

    // Exchanges the adjacent blocks a[0..p) and a[p..p+q), through buf when one of them fits.
    static void exchange(T* a, size_t p, size_t q, T* buf, size_t cap) {
        if (p == 0 || q == 0) return;
        if (p <= q && p <= cap) {
            std::memcpy(buf, a, p * sizeof(T));
            std::memmove(a, a + p, q * sizeof(T));
            std::memcpy(a + q, buf, p * sizeof(T));
        } else if (q <= cap) {
            std::memcpy(buf, a + p, q * sizeof(T));
            std::memmove(a + q, a, p * sizeof(T));
            std::memcpy(a, buf, q * sizeof(T));
        } else {
            std::rotate(a, a + p, a + p + q);
        }
    }

    static void merge(T* a, size_t nl, size_t nr, T* buf, Less& less) { merges::merge(a, nl, nr, buf, less); }
};

// =================================================================================================
// Generic path (spec §9.1): any random-access iterator and any movable type. The same structure
// with insertion sort, a swapping partition and merges that move through uninitialised scratch.
// =================================================================================================

// Owns the elements that were move-constructed into raw scratch storage. If a move constructor
// throws, the elements built so far are destroyed before the exception leaves.
template <class T>
class scratch_run {
public:
    template <class V>
    scratch_run(T* buf, const V& from, size_t n) : buf_(buf) {
        scope_guard undo{[&] { std::destroy_n(buf_, count_); }};
        for (; count_ != n; ++count_) ::new (static_cast<void*>(buf_ + count_)) T(detail::take(from, count_));
        undo.dismiss();
    }
    scratch_run(const scratch_run&) = delete;
    scratch_run& operator=(const scratch_run&) = delete;
    ~scratch_run() { std::destroy_n(buf_, count_); }

private:
    T* buf_;
    size_t count_ = 0;
};

template <class Cfg, class It, class Less>
struct generic_kernel {
    using config = Cfg;
    using iterator = It;
    using value_type = typename element<It>::type;
    using T = value_type;

    static constexpr bool cheap = false;
    static constexpr size_t leaf_max = leaf_max_generic;
    static constexpr size_t sparse_ratio = sparse_ratio_default;
    // 16 KiB of stack, at least four elements; an element above 4 KiB gets no buffer, and its
    // no-heap merges are block exchanges all the way down.
    static constexpr size_t stack_buffer = sizeof(T) > stack_element_max
                                               ? 0
                                               : std::clamp<size_t>(stack_buffer_bytes / sizeof(T), 4,
                                                                    stack_buffer_max);
    static constexpr bool exchange_uses_scratch = false;

    // Insertion sort by moves.
    static void leaf_sort(It v, size_t n, Less& less) {
        for (size_t i = 1; i < n; ++i) {
            if (!less(v[i], v[i - 1])) continue;
            T tmp(detail::take(v, i));
            size_t hole = i;
            scope_guard place{[&] { v[hole] = std::move(tmp); }};
            do {
                v[hole] = detail::take(v, hole - 1);
                --hole;
            } while (hole != 0 && less(tmp, v[hole - 1]));
            place.run();
        }
    }

    static void heapsort(It v, size_t n, Less& less) {
        const auto sift = [&](size_t i, size_t m) {
            for (;;) {
                size_t c = 2 * i + 1;
                if (c >= m) break;
                if (c + 1 < m && less(v[c], v[c + 1])) ++c;
                if (!less(v[i], v[c])) break;
                detail::swap_elements(v, i, c);
                i = c;
            }
        };
        for (size_t i = n / 2; i-- > 0;) sift(i, n);
        for (size_t m = n; m-- > 1;) {
            detail::swap_elements(v, 0, m);
            sift(0, m);
        }
    }

    // Crossing-pointer partition by swaps with the contract of the fast path's: `pred` holds
    // exactly on v[0..k), and it is evaluated once per element.
    template <class Pred>
    static size_t partition(It v, size_t n, Pred pred) {
        size_t i = 0, j = n;  // pred holds on v[0..i) and fails on v[j..n)
        for (;;) {
            while (i != j && pred(v[i])) ++i;
            if (i == j) break;
            --j;  // v[i] fails; look for an element to exchange it with
            while (i != j && !pred(v[j])) --j;
            if (i == j) break;
            detail::swap_elements(v, i, j);
            ++i;
        }
        return i;
    }

    // The pivot is referenced in place at v[0] instead of being copied.
    static size_t split(It v, size_t n, size_t pi, Less& less) {
        if (pi != 0) detail::swap_elements(v, 0, pi);
        const size_t lt = partition(v + 1, n - 1, [&](const auto& x) -> bool { return less(x, v[0]); });
        if (lt != 0) detail::swap_elements(v, 0, lt);
        return lt;
    }

    static size_t strip_equal(It v, size_t n, size_t pi, Less& less) {
        if (pi != 0) detail::swap_elements(v, 0, pi);
        return 1 + partition(v + 1, n - 1, [&](const auto& x) -> bool { return !less(v[0], x); });
    }

    template <class P>
    static size_t strip_not_greater(It v, size_t n, const P& pivot, Less& less) {
        return partition(v, n, [&](const auto& x) -> bool { return !less(pivot, x); });
    }

    // Spec §6.3 verbatim: the chain end and its predecessor are read in place, and accept and
    // evict are swaps.
    template <bool Desc>
    static std::pair<size_t, size_t> scan_chain(It a, size_t n, size_t i, size_t j, Less& less) {
        size_t w = j, k = j, top = j, r = 0, c = 0;
        while (k < n) {
            if (!detail::breaks<Desc>(less, a[k], a[w - 1])) {  // accept
                if (w != k) detail::swap_elements(a, w, k);
                ++w;
                ++k;
                r = 0;
                if (w > top) {
                    top = w;
                    c = 0;
                } else if (detail::breaks<Desc>(less, a[w - 2], a[w - 1])) {  // strictly beyond the old end
                    c = 0;
                }
                continue;
            }
            bool evict = !detail::breaks<Desc>(less, a[k], a[w - 2]);
            if (!evict && r != 0 && w - i > 2) {  // lagged pop
                --w;
                evict = !detail::breaks<Desc>(less, a[k], a[w - 2]);
            }
            if (evict) {
                detail::swap_elements(a, k, w - 1);
                r = 0;
            } else {
                ++r;
            }
            ++k;
            ++c;
            if (k - w > (w - i) / outlier_div || c == hard_stop) {
                const size_t undo = r > 1 ? r - 1 : 0;
                return {std::min(w + undo, k - r), k - r};
            }
        }
        return {w, n};
    }

    // Behind a proxy reference the blocks are exchanged by three reversals, which only use
    // iter_swap: to rotate by one position, std::ranges::rotate of libstdc++ (seen in GCC 15.3)
    // saves an element with `auto t = std::move(*it)`, which copies the proxy and loses the element.
    static void exchange(It a, size_t p, size_t q, T*, size_t) {
        if (p == 0 || q == 0) return;
        const auto first = detail::base(a), middle = detail::base(a + p), last = detail::base(a + p + q);
        if constexpr (std::same_as<decltype(a[0]), T&>) {
            std::ranges::rotate(first, middle, last);
        } else {
            std::ranges::reverse(first, middle);
            std::ranges::reverse(middle, last);
            std::ranges::reverse(first, last);
        }
    }

    // -- merges by moves. The run in scratch is owned by a scratch_run, declared before the guard
    //    that moves its unmerged part back, so the elements are destroyed only after that. The
    //    guard does its work in the destructor only when a comparator exception unwinds; a merge
    //    that completes runs it as an ordinary statement.

    // nl <= nr: classic forward merge, galloping after gallop_dense outputs in a row from one side.
    static void merge_forward(It a, size_t nl, size_t nr, T* buf, Less& less) {
        const scratch_run<T> left(buf, a, nl);
        const size_t re = nl + nr;
        size_t l = 0, r = nl, out = 0;  // out + (nl - l) == r: no element is ever moved onto itself
        scope_guard finish{[&] {
            for (; l != nl; ++l, ++out) a[out] = std::move(buf[l]);
        }};
        size_t streak = 0;
        bool last = false;
        while (l != nl && r != re) {
            const bool c = less(a[r], buf[l]);
            if (c)
                a[out++] = detail::take(a, r++);
            else
                a[out++] = std::move(buf[l++]);
            streak = c == last ? streak + 1 : 1;
            last = c;
            if (Cfg::gallop && streak >= gallop_dense && l != nl && r != re) {
                streak = 0;
                if (c) {
                    const size_t q = detail::gallop_first_ge(a, r, re, buf[l], less);
                    std::ranges::move(detail::base(a + r), detail::base(a + q), detail::base(a + out));
                    out += q - r;
                    r = q;
                } else {
                    const size_t q = detail::gallop_first_gt(buf, l, nl, a[r], less);
                    std::ranges::move(buf + l, buf + q, detail::base(a + out));
                    out += q - l;
                    l = q;
                }
            }
        }
        finish.run();
    }

    // nr < nl: the mirror image, from the back.
    static void merge_backward(It a, size_t nl, size_t nr, T* buf, Less& less) {
        const scratch_run<T> right(buf, a + nl, nr);
        size_t l = nl, r = nr, out = nl + nr;  // l + r == out
        scope_guard finish{[&] {
            while (r != 0) a[--out] = std::move(buf[--r]);
        }};
        size_t streak = 0;
        bool last = false;
        while (l != 0 && r != 0) {
            const bool c = less(buf[r - 1], a[l - 1]);
            if (c)
                a[--out] = detail::take(a, --l);
            else
                a[--out] = std::move(buf[--r]);
            streak = c == last ? streak + 1 : 1;
            last = c;
            if (Cfg::gallop && streak >= gallop_dense && l != 0 && r != 0) {
                streak = 0;
                if (c) {
                    const size_t p = detail::gallop_suffix_gt(a, 0, l, buf[r - 1], less);
                    std::ranges::move_backward(detail::base(a + p), detail::base(a + l), detail::base(a + out));
                    out -= l - p;
                    l = p;
                } else {
                    const size_t p = detail::gallop_suffix_ge(buf, 0, r, a[l - 1], less);
                    out -= r - p;
                    std::ranges::move(buf + p, buf + r, detail::base(a + out));
                    r = p;
                }
            }
        }
        finish.run();
    }

    // One-sided merges (spec §8.5), used only with Cfg::gallop: a gallop on the long side per
    // element of the short run, then one block move. After gallop_sparse short elements in a row
    // with no long one between them, the short side gallops as well, so a block of equal keys
    // costs O(lg) comparisons whichever side it is on.

    static void sparse_left(It a, size_t nl, size_t nr, T* buf, Less& less) {
        const scratch_run<T> left(buf, a, nl);
        const It right = a + nl;
        size_t li = 0, r = 0, streak = 0;  // pending: buf[li..nl), right[r..nr); hole: a[li+r .. nl+r)
        scope_guard finish{[&] {
            for (; li != nl; ++li) a[li + r] = std::move(buf[li]);
        }};
        while (li != nl && r != nr) {
            const size_t q = detail::gallop_first_ge(right, r, nr, buf[li], less, 1);
            std::ranges::move(detail::base(right + r), detail::base(right + q), detail::base(a + li + r));
            streak = q == r ? streak + 1 : 0;
            r = q;
            a[li + r] = std::move(buf[li]);
            ++li;
            if (streak >= gallop_sparse && li != nl && r != nr) {
                streak = 0;
                const size_t q2 = detail::gallop_first_gt(buf, li, nl, right[r], less);
                std::ranges::move(buf + li, buf + q2, detail::base(a + li + r));
                li = q2;
            }
        }
        finish.run();
    }

    static void sparse_right(It a, size_t nl, size_t nr, T* buf, Less& less) {
        const scratch_run<T> right(buf, a + nl, nr);
        size_t l = nl, s = nr, streak = 0;  // pending: a[0..l), buf[0..s); hole: a[l .. l+s)
        scope_guard finish{[&] {
            for (; s != 0; --s) a[l + s - 1] = std::move(buf[s - 1]);
        }};
        while (s != 0 && l != 0) {
            const size_t p = detail::gallop_suffix_gt(a, 0, l, buf[s - 1], less, 1);
            std::ranges::move_backward(detail::base(a + p), detail::base(a + l), detail::base(a + l + s));
            streak = p == l ? streak + 1 : 0;
            l = p;
            a[l + s - 1] = std::move(buf[s - 1]);
            --s;
            if (streak >= gallop_sparse && s != 0 && l != 0) {
                streak = 0;
                const size_t p2 = detail::gallop_suffix_ge(buf, 0, s, a[l - 1], less);
                std::ranges::move(buf + p2, buf + s, detail::base(a + l + p2));
                s = p2;
            }
        }
        finish.run();
    }

    // Without Cfg::gallop every merge is the linear one.
    static void merge(It a, size_t nl, size_t nr, T* buf, Less& less) {
        if (nl <= nr) {
            if (Cfg::gallop && nl <= nr / sparse_ratio)
                sparse_left(a, nl, nr, buf, less);
            else
                merge_forward(a, nl, nr, buf, less);
        } else {
            if (Cfg::gallop && nr <= nl / sparse_ratio)
                sparse_right(a, nl, nr, buf, less);
            else
                merge_backward(a, nl, nr, buf, less);
        }
    }
};

// =================================================================================================
// Shared structure: quicksort, scanner, merge stack. `K` is one of the two kernels above.
// =================================================================================================

// ---- quicksort core (spec §5.4) -----------------------------------------------------------------

// `anc` is the nearest pivot on whose right side v[0..n) lies. It is final and outside the range,
// so it stays valid. `budget` is the number of bad partitions still allowed on this path.
template <class K, class Less>
void quicksort(typename K::iterator v, size_t n, std::optional<typename K::iterator> anc, unsigned budget, Rng& rng,
               Less& less) {
    using Cfg = typename K::config;
    [[maybe_unused]] typename Cfg::quicksort_frame frame;
    for (;;) {
        if (n <= K::leaf_max) {
            K::leaf_sort(v, n, less);
            return;
        }
        if (budget == 0) {
            Cfg::on_heapsort(n);
            K::heapsort(v, n, less);
            return;
        }
        const size_t pi = Cfg::pivot_first ? 0 : detail::pseudomedian(v, n, detail::sample_height(n), rng, less);
        const size_t eighth = n / bad_div;

        if (anc && !less(**anc, v[pi])) {
            // Rule A: the pivot equals the ancestor pivot, so nothing here is below it. Strip the
            // equal elements. An inconsistent comparator may strip none; the budget then ends the loop.
            const size_t eq = K::strip_equal(v, n, pi, less);
            budget -= eq < eighth;
            v += eq;
            n -= eq;
            anc.reset();
            continue;
        }

        const size_t lt = K::split(v, n, pi, less);
        const size_t nl = lt;
        typename K::iterator rv = v + (lt + 1);
        size_t nr = n - 1 - lt;
        std::optional<typename K::iterator> ranc{v + lt};

        if (nl < eighth) {
            // Rule C: suspiciously few elements below the pivot. Strip those equal to it.
            const size_t eq = K::strip_not_greater(rv, nr, v[lt], less);
            rv += eq;
            nr -= eq;
            ranc.reset();
        }
        budget -= std::max(nl, nr) > n - eighth;

        // Recurse into the smaller side, loop on the larger: the depth stays within floor(lg n).
        if (nl < nr) {
            detail::quicksort<K>(v, nl, anc, budget, rng, less);
            v = rv;
            n = nr;
            anc = ranc;
        } else {
            detail::quicksort<K>(rv, nr, ranc, budget, rng, less);
            n = nl;
        }
    }
}

// `seed_mix` is 0 for the reproducible, length-derived default seed.
template <class K, class Less>
void quicksort_top(typename K::iterator v, size_t n, Less& less, u64 seed_mix) {
    if (n < 2) return;
    Rng rng{((static_cast<u64>(n) * golden) ^ seed_mix) | 1};
    detail::quicksort<K>(v, n, std::nullopt, floor_lg(n) + 1, rng, less);
}

// ---- run scanner (spec §6) ----------------------------------------------------------------------

struct Piece {
    size_t len;
    bool sorted;
};

// Cuts the array into pieces, left to right: S pieces are sorted ascending (after an in-place
// reversal), U pieces are unsorted.
template <class K, class Less>
class Scanner {
    using iterator = typename K::iterator;

public:
    Scanner(iterator a, size_t n, Less& less) noexcept
        : a_(a), n_(n), min_run_(min_run(n, K::config::scratch_div == 0)), max_stride_(max_stride(n)), less_(less) {}

    // The piece that starts at i < n.
    Piece next(size_t i) {
        if (head_ != count_) return queue_[head_++];
        head_ = count_ = 0;
        const size_t rem = n_ - i;
        size_t skipped = 0;  // length of the U piece gathered from failed probes
        while (rem - skipped >= min_run_) {
            const size_t p = i + skipped;
            const Probe pr = probe(p);
            if (pr.chain_end - p >= min_run_) {
                if (pr.desc) std::ranges::reverse(detail::base(a_ + p), detail::base(a_ + pr.chain_end));
                stride_ = first_stride;
                if (skipped != 0) queue_[count_++] = {skipped, false};
                queue_[count_++] = {pr.chain_end - p, true};
                if (pr.end != pr.chain_end) queue_[count_++] = {pr.end - pr.chain_end, false};  // outliers
                return queue_[head_++];
            }
            // Retry at an exponentially growing distance: O(n^(1/3)) probes on random input.
            skipped += std::max(stride_, pr.end - p);
            stride_ = std::min(2 * stride_, max_stride_);
            if (skipped >= rem) break;
            if (skipped >= max_stride_) return {skipped, false};
        }
        return {rem, false};
    }

private:
    struct Probe {
        size_t chain_end, end;  // chain a[p..chain_end), its outliers a[chain_end..end)
        bool desc;
    };

    // Maximal weakly monotone extension, in a known direction, of a run that ends at j.
    template <bool Desc>
    size_t extend(size_t j) {
        if constexpr (K::cheap) {
            // Eight pairs per branch. A sorted input still costs one comparison per element; a
            // block that fails is re-read by the loop below.
            while (n_ - j >= 8) {
                bool broken = false;
                for (size_t t = 0; t < 8; ++t) broken |= detail::breaks<Desc>(less_, a_[j + t], a_[j + t - 1]);
                if (broken) break;
                j += 8;
            }
        }
        while (j < n_ && !detail::breaks<Desc>(less_, a_[j], a_[j - 1])) ++j;
        return j;
    }

    // The same for a run that is a plateau so far, scanned as an ascending run: its direction is
    // still open, and if it ends in a descent the scan goes on downwards. No pair may be compared
    // twice on the way (spec §1: a plateau followed by a strict descent costs n + 4 comparisons),
    // so the unrolled form keeps the result of every pair, one bit each, instead of one bit per
    // block. Returns the first index whose element breaks the ascending run, or n, and in
    // `descents` the number of strict descents already known to follow that element directly.
    // Out of line, so that the loops of extend() compile exactly as they do without it.
    LAMINAR_NOINLINE size_t extend_plateau(size_t j, size_t& descents) {
        descents = 0;
        if constexpr (K::cheap) {
            while (n_ - j >= plateau_block) {
                // The bits are disjoint, so the sum is their union; written as a sum, the loop is
                // a reduction that GCC vectorises as well (a chain of ORs of shifted bits it does not).
                std::uint64_t outcomes = 0;
                for (size_t t = 0; t < plateau_block; ++t)
                    outcomes += std::uint64_t{static_cast<bool>(less_(a_[j + t], a_[j + t - 1]))} << t;
                const auto broken = static_cast<std::uint32_t>(outcomes);
                if (broken != 0) {
                    const int first = std::countr_zero(broken);
                    descents = static_cast<size_t>(std::countr_one((broken >> first) >> 1));
                    return j + static_cast<size_t>(first);
                }
                j += plateau_block;
            }
        }
        while (j < n_ && !less_(a_[j], a_[j - 1])) ++j;
        return j;
    }

    Probe probe(size_t p) {
        // 1. Prefilter: 8 comparisons, branch-free. A random window passes with probability 1/60.
        unsigned down = 0, up = 0;
        for (size_t t = 0; t + 1 < prefilter; ++t) {
            const bool d = less_(a_[p + t + 1], a_[p + t]), u = less_(a_[p + t], a_[p + t + 1]);
            down += d;
            up += u;
        }
        if (down != 0 && up != 0) return {p, p, false};

        // 2. Strict extension. A plateau that ends in a descent continues as a descending run,
        //    through the strict descents the ascending scan has already seen: every pair of a
        //    plateau followed by a strict descent is compared exactly once.
        bool desc = down != 0;
        size_t j = p + prefilter;
        if (!desc) {
            size_t descents = 0;
            j = up != 0 ? extend<false>(j) : extend_plateau(j, descents);
            if (j < n_ && !less_(a_[p], a_[j - 1])) {
                desc = true;
                j += 1 + descents;
            }
        }
        if (desc) j = extend<true>(j);

        // 3. Tolerant extension.
        if (K::config::tolerant && j < n_ && j - p >= tolerant_min) {
            const auto [w, end] = desc ? K::template scan_chain<true>(a_, n_, p, j, less_)
                                       : K::template scan_chain<false>(a_, n_, p, j, less_);
            return {w, end, desc};
        }
        return {j, j, desc};
    }

    iterator a_;
    size_t n_, min_run_, max_stride_;
    size_t stride_ = first_stride;
    Less& less_;
    Piece queue_[3] = {};
    unsigned head_ = 0, count_ = 0;
};

// ---- scratch (spec §8.1) ------------------------------------------------------------------------

// Lazily allocated raw storage. Its content is dead between merges, so growing does not copy.
template <class Cfg, class T>
class Scratch {
public:
    explicit Scratch(size_t max_cap) noexcept : max_cap_(max_cap) {}
    Scratch(const Scratch&) = delete;
    Scratch& operator=(const Scratch&) = delete;
    ~Scratch() { release(); }

    // Storage for `need` elements, or nullptr. A failure latches.
    T* get(size_t need) noexcept {
        if (need <= cap_) return buf_;
        if (failed_ || need > max_cap_) {
            failed_ = true;
            return nullptr;
        }
        const size_t want = std::min(max_cap_, std::max(need, 2 * cap_));
        release();
        // A size in bytes that does not fit in size_t is a failed allocation like any other.
        if (want <= std::numeric_limits<size_t>::max() / sizeof(T))
            buf_ = static_cast<T*>(Cfg::allocate(want * sizeof(T), alignof(T)));
        if (buf_ == nullptr) {
            failed_ = true;
            return nullptr;
        }
        cap_ = want;
        return buf_;
    }

    bool failed() const noexcept { return failed_; }

private:
    void release() noexcept {
        if (buf_ != nullptr) Cfg::deallocate(buf_, alignof(T));
        buf_ = nullptr;
        cap_ = 0;
    }

    T* buf_ = nullptr;
    size_t cap_ = 0, max_cap_;
    bool failed_ = false;
};

// ---- merging two adjacent runs (spec §8.2, §8.6) ------------------------------------------------

// Uninitialised storage for N elements on the stack: the merge buffer of the no-heap profile.
// The byte array provides storage for an array T[N] whose elements have not been created yet;
// std::launder turns the address of the bytes into a pointer to that array.
template <class T, size_t N>
struct stack_buffer {
    alignas(T) std::byte storage[N * sizeof(T)];
    T* data() noexcept { return *std::launder(reinterpret_cast<T(*)[N]>(storage)); }
};
template <class T>
struct stack_buffer<T, 0> {
    T* data() noexcept { return nullptr; }
};

// No-heap merge of the sorted runs a[0..nl) and a[nl..nl+nr) with a buffer of `cap` elements:
// split the output in half at its co-rank, exchange the two middle blocks, recurse on both halves.
// Both halves are shorter than the whole, so with cap == 0 the recursion ends at single elements.
template <class K, class Less>
void merge_in_place(typename K::iterator a, size_t nl, size_t nr, typename K::value_type* buf, size_t cap, Less& less) {
    while (nl != 0 && nr != 0) {
        if (std::min(nl, nr) <= cap) {
            K::merge(a, nl, nr, buf, less);
            return;
        }
        const size_t h = (nl + nr) / 2;
        const size_t i = detail::corank(a, a + nl, h, h > nr ? h - nr : 0, std::min(h, nl), less), j = h - i;
        K::exchange(a + i, nl - i, j, buf, cap);  // a[i..nl) and the first j right elements
        detail::merge_in_place<K>(a, i, j, buf, cap, less);
        a += h;
        nl -= i;
        nr -= j;
    }
}

// Merges the sorted, non-empty runs a[lo..mid) and a[mid..hi). Returns false, with the array
// untouched, if scratch is needed and cannot be had.
template <class K, class Less>
bool merge_adjacent(typename K::iterator a, size_t lo, size_t mid, size_t hi,
                    Scratch<typename K::config, typename K::value_type>& scratch, Less& less) {
    using T = typename K::value_type;
    constexpr bool no_heap = K::config::scratch_div == 0;
    if (!less(a[mid], a[mid - 1])) return true;  // already in order

    if (less(a[hi - 1], a[lo])) {  // the right run lies entirely below the left one: exchange them
        const size_t nl = mid - lo, nr = hi - mid;
        if constexpr (!K::exchange_uses_scratch) {
            K::exchange(a + lo, nl, nr, nullptr, 0);
        } else if constexpr (no_heap) {
            stack_buffer<T, K::stack_buffer> buf;
            K::exchange(a + lo, nl, nr, buf.data(), K::stack_buffer);
        } else {
            T* const buf = scratch.get(std::min(nl, nr));
            K::exchange(a + lo, nl, nr, buf, buf != nullptr ? std::min(nl, nr) : 0);
        }
        return true;
    }

    // Trim the elements that are already in their final position.
    const size_t placed = detail::partition_point(mid - lo, [&](size_t t) { return !less(a[mid], a[lo + t]); });
    const size_t nl = mid - lo - placed;
    const size_t nr = detail::partition_point(hi - mid, [&](size_t t) { return less(a[mid + t], a[mid - 1]); });
    if (nl == 0 || nr == 0) return true;  // only with an inconsistent comparator
    lo += placed;

    if constexpr (no_heap) {
        stack_buffer<T, K::stack_buffer> buf;
        detail::merge_in_place<K>(a + lo, nl, nr, buf.data(), K::stack_buffer, less);
    } else {
        T* const buf = scratch.get(std::min(nl, nr));
        if (buf == nullptr) return false;
        K::merge(a + lo, nl, nr, buf, less);
    }
    return true;
}

// ---- driver (spec §7) ---------------------------------------------------------------------------

struct Run {
    size_t start, len;
    bool sorted;
    bool pristine;  // sorted exactly as the scanner delivered it: no work is invested in it yet
};

template <size_t Div>
constexpr size_t scratch_cap(size_t n) noexcept {
    if constexpr (Div == 0)
        return 0;
    else
        return n / Div;
}

template <class K, class Less>
class Driver {
    using iterator = typename K::iterator;
    using Cfg = typename K::config;

public:
    Driver(iterator a, size_t n, Less& less, u64 seed_mix) noexcept
        : a_(a), n_(n), less_(less), seed_mix_(seed_mix), scratch_(detail::scratch_cap<Cfg::scratch_div>(n)) {}

    void run() {
        Scanner<K, Less> scanner(a_, n_, less_);
        Run stack[run_stack_cap];
        std::uint8_t power[run_stack_cap];
        size_t sp = 0, idx = 0;
        Run prev{0, 0, true, false};  // dummy, never merged
        for (;;) {
            Run next{n_, 0, true, false};
            unsigned desired = 0;  // 0 at the end collapses the whole stack
            if (idx < n_) {
                const Piece piece = scanner.next(idx);
                Cfg::on_piece(idx, piece.len, piece.sorted);
                next = {idx, piece.len, piece.sorted, piece.sorted};
                // Doubled midpoints of prev and next. The first piece follows the dummy, not a run,
                // and power[0] is never read, so its two divisions are skipped.
                if (idx != 0) desired = merge_power(prev.start + idx, 2 * idx + piece.len, n_);
            }
            while (sp > 1 && power[sp - 1] >= desired) {
                prev = merge_runs(stack[sp - 1], prev);
                --sp;
            }
            stack[sp] = prev;
            power[sp] = static_cast<std::uint8_t>(desired);
            Cfg::on_run_stack(sp);
            if (idx >= n_) break;
            ++sp;
            idx += next.len;
            prev = next;
        }
        if (!prev.sorted) detail::quicksort_top<K>(a_ + prev.start, prev.len, less_, seed_mix_);
    }

private:
    // Logical merge of two adjacent stack entries; `left` ends where `right` starts.
    Run merge_runs(const Run& left, const Run& right) {
        if (left.len == 0) return right;
        if (right.len == 0) return left;
        const size_t m = left.len + right.len;
        Run out{left.start, m, false, false};
        if (!left.sorted && !right.sorted) return out;  // lazy concatenation
        if (scratch_.failed()) return out;              // everything is left to the final quicksort
        if (left.sorted != right.sorted) {
            const Run& s = left.sorted ? left : right;
            const Run& u = left.sorted ? right : left;
            // Melt rule: a pristine run too short to pay for a merge joins the unsorted run.
            if (s.pristine && product_less(s.len, floor_lg(m) + 1, kappa, m)) return out;
            detail::quicksort_top<K>(a_ + u.start, u.len, less_, seed_mix_);
        }
        out.sorted = detail::merge_adjacent<K>(a_, left.start, right.start, right.start + right.len, scratch_, less_);
        return out;
    }

    iterator a_;
    size_t n_;
    Less& less_;
    u64 seed_mix_;
    Scratch<Cfg, typename K::value_type> scratch_;
};

template <class K, class Less>
LAMINAR_NOINLINE void sort_range(typename K::iterator a, size_t n, Less& less, u64 seed_mix) {
    if (n <= K::leaf_max) {
        K::leaf_sort(a, n, less);
        return;
    }
    if constexpr (K::config::runs)
        Driver<K, Less>(a, n, less, seed_mix).run();
    else
        detail::quicksort_top<K>(a, n, less, seed_mix);
}

// ---- entry ---------------------------------------------------------------------------------------

template <class T>
inline constexpr bool fast_path_eligible =
    std::is_trivially_copyable_v<T> && std::is_trivially_copy_constructible_v<T> &&
    std::is_trivially_copy_assignable_v<T> && std::is_trivially_move_assignable_v<T> &&
    std::is_default_constructible_v<T> && sizeof(T) <= fast_max_size;

// +1 if `Less` is the natural ascending order of T, -1 if it is the natural descending order.
template <class Less, class T>
inline constexpr int natural_order =
    (std::same_as<Less, std::less<>> || std::same_as<Less, std::less<T>> || std::same_as<Less, std::ranges::less>) ? 1
    : (std::same_as<Less, std::greater<>> || std::same_as<Less, std::greater<T>> ||
       std::same_as<Less, std::ranges::greater>)
        ? -1
        : 0;

// True if x is a NaN. float and double are tested by reading their bit pattern from memory via
// memcpy (avoiding by-value floating-point parameters that -ffast-math may annotate as nofpclass).
template <std::floating_point T>
LAMINAR_ALWAYS_INLINE bool is_nan(const T& x) noexcept {
    using limits = std::numeric_limits<T>;
    if constexpr (limits::radix == 2 && limits::digits == 24 && sizeof(T) == 4) {
        std::uint32_t bits = 0;
        std::memcpy(&bits, std::addressof(x), sizeof(bits));
        return (bits & 0x7FFFFFFFu) > 0x7F800000u;
    } else if constexpr (limits::radix == 2 && limits::digits == 53 && sizeof(T) == 8) {
        u64 bits = 0;
        std::memcpy(&bits, std::addressof(x), sizeof(bits));
        return (bits & 0x7FFFFFFFFFFFFFFFu) > 0x7FF0000000000000u;
    } else {
        return x != x;
    }
}

// Moves the NaNs of v[0..n) to the front (or to the back) and returns their number. Behind an
// iterator whose reference is exactly T& the elements are exchanged as raw bytes, so every NaN
// payload and both zeros keep their exact representation; any other iterator exchanges them
// through its own iter_swap.
template <class V>
size_t separate_nans(const V& v, size_t n, bool to_front) {
    using T = typename element<V>::type;
    const auto nan_at = [&](size_t i) -> bool {
        if constexpr (std::same_as<decltype(v[i]), T&>) {
            return detail::is_nan(v[i]);
        } else {
            const T x = v[i];
            return detail::is_nan(x);
        }
    };
    const auto exchange = [&](size_t i, size_t j) {
        if constexpr (std::same_as<decltype(v[i]), T&>) {
            unsigned char tmp[sizeof(T)];
            std::memcpy(tmp, std::addressof(v[i]), sizeof(T));
            std::memcpy(std::addressof(v[i]), std::addressof(v[j]), sizeof(T));
            std::memcpy(std::addressof(v[j]), tmp, sizeof(T));
        } else {
            detail::swap_elements(v, i, j);
        }
    };
    size_t lo = 0, hi = n;  // v[0..lo) and v[hi..n) are settled
    for (;;) {
        while (lo != hi && nan_at(lo) == to_front) ++lo;
        while (lo != hi && nan_at(hi - 1) != to_front) --hi;
        if (lo == hi) break;
        exchange(lo++, --hi);
    }
    return to_front ? lo : n - lo;
}

// Sorts v[0..n), n >= 2, where V is a raw pointer or a cursor.
template <class Cfg, class V, class Less>
void sort_values(V v, size_t n, Less& less, u64 seed_mix) {
    using T = typename element<V>::type;
    if constexpr (std::floating_point<T> && natural_order<Less, T> != 0) {
        // A NaN compares unordered with everything, which is not a strict weak order. Set the
        // NaNs aside, where a total order with NaN below every number would put them.
        constexpr bool ascending = natural_order<Less, T> > 0;
        const size_t nans = detail::separate_nans(v, n, ascending);
        if (ascending) v += nans;
        n -= nans;
        if (n < 2) return;
    }
    if constexpr (std::is_pointer_v<V> && fast_path_eligible<T>)
        detail::sort_range<fast_kernel<Cfg, T, Less>>(v, n, less, seed_mix);
    else
        detail::sort_range<generic_kernel<Cfg, V, Less>>(v, n, less, seed_mix);
}

[[noreturn]] inline void length_overflow() {
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
    throw std::length_error("laminar::sort: the range has 2^62 or more elements");
#else
    std::abort();
#endif
}

template <class Cfg, class It, class Less>
void sort_impl(It first, It last, Less& less, u64 seed_mix) {
    using Diff = std::iter_difference_t<It>;
    const Diff count = last - first;
    if (count < 2) return;  // empty, one element, or a reversed range
    // The length must fit the index type. A difference type that cannot exceed it is not tested.
    if constexpr (std::numeric_limits<Diff>::digits > length_bits) {
        if ((count >> length_bits) != 0) detail::length_overflow();
    }
    const size_t n = static_cast<size_t>(count);
    if constexpr (std::contiguous_iterator<It>)
        detail::sort_values<Cfg>(std::to_address(first), n, less, seed_mix);
    else
        detail::sort_values<Cfg>(cursor<It>{first}, n, less, seed_mix);
}

}  // namespace detail

inline namespace LAMINAR_DETAIL_ABI {

// Sorts [first, last) with the reproducible, length-derived pivot seed.
template <std::random_access_iterator It, class Less = std::less<>>
    requires std::permutable<It>
void sort(It first, It last, Less less = {}) {
    detail::sort_impl<Config>(first, last, less, 0);
}

// Sorts [first, last), sampling pivots from `seed`: the expected-case bounds then hold for every
// input, not just for inputs chosen without knowledge of the seed.
template <std::random_access_iterator It, class Less = std::less<>>
    requires std::permutable<It>
void sort(It first, It last, Less less, std::uint64_t seed) {
    detail::sort_impl<Config>(first, last, less, detail::mix_seed(seed));
}

// As sort(), but never allocates: runs are merged through a buffer on the stack (512 elements of
// up to 32 bytes, 16 KiB of larger ones, none for elements above 4 KiB).
template <std::random_access_iterator It, class Less = std::less<>>
    requires std::permutable<It>
void sort_no_heap(It first, It last, Less less = {}) {
    detail::sort_impl<NoHeapConfig>(first, last, less, 0);
}

template <std::random_access_iterator It, class Less = std::less<>>
    requires std::permutable<It>
void sort_no_heap(It first, It last, Less less, std::uint64_t seed) {
    detail::sort_impl<NoHeapConfig>(first, last, less, detail::mix_seed(seed));
}

}  // namespace LAMINAR_DETAIL_ABI

// Sorts with an explicit policy `Cfg` derived from Config (ablations, instrumentation).
template <class Cfg, std::random_access_iterator It, class Less = std::less<>>
    requires std::permutable<It>
void sort_with(It first, It last, Less less = {}) {
    detail::sort_impl<Cfg>(first, last, less, 0);
}

template <class Cfg, std::random_access_iterator It, class Less = std::less<>>
    requires std::permutable<It>
void sort_with(It first, It last, Less less, std::uint64_t seed) {
    detail::sort_impl<Cfg>(first, last, less, detail::mix_seed(seed));
}

}  // namespace laminar

#undef LAMINAR_DETAIL_ABI
#undef LAMINAR_DETAIL_ABI_EXPAND
#undef LAMINAR_DETAIL_ABI_PASTE
#undef LAMINAR_ALWAYS_INLINE
#undef LAMINAR_NOINLINE
#undef LAMINAR_LAMBDA_INLINE
#undef LAMINAR_NET_2
#undef LAMINAR_NET_3
#undef LAMINAR_NET_4
#undef LAMINAR_NET_5
#undef LAMINAR_NET_6
#undef LAMINAR_NET_7
#undef LAMINAR_NET_8
#undef LAMINAR_NET_9
#undef LAMINAR_NET_10
#undef LAMINAR_NET_11
#undef LAMINAR_NET_12
#undef LAMINAR_NET_13
#undef LAMINAR_NET_14
#undef LAMINAR_NET_15
#undef LAMINAR_NET_16

#endif  // LAMINAR_SORT_HPP_INCLUDED
