//! A bottom-up merge sort that spends nearly all its comparisons in fixed comparator networks:
//!
//! - Blocks of `BLOCK` elements are sorted with Batcher's odd-even merge sort network.
//! - Runs are merged pairwise, each merge is cut into output segments of `SEGMENT` elements.
//! - There are no searches. For each segment a single half-cleaner layer selects its elements. They
//!   are gathered in the output and sorted there by a bitonic merger.
//!
//! Every comparison is part of a fixed network, only how far the runs advance depends on the data.

use std::cmp::Ordering;
use std::mem::{self, ManuallyDrop, SizedTypeProperties};
use std::ops::Range;
use std::ptr;
use std::slice;

sort_impl!("rust_network_merge_shc_unstable");

#[inline]
pub fn sort<T: Ord>(v: &mut [T]) {
    sort_impl(v, &mut |a, b| a.lt(b));
}

#[inline]
pub fn sort_by<T, F: FnMut(&T, &T) -> Ordering>(v: &mut [T], mut compare: F) {
    sort_impl(v, &mut |a, b| compare(a, b) == Ordering::Less);
}

/// Length of the initial runs.
const BLOCK: usize = 32;

/// Length of the output segments, has to be a power of two.
const SEGMENT: usize = 8;
const _: () = assert!(SEGMENT.is_power_of_two());

fn sort_impl<T, F: FnMut(&T, &T) -> bool>(v: &mut [T], is_less: &mut F) {
    if T::IS_ZST {
        // Sorting has no meaningful behavior on zero-sized types. Do nothing.
        return;
    }

    for block in v.chunks_mut(BLOCK) {
        sort_block(block, is_less);
    }

    let len = v.len();
    if len <= BLOCK {
        return;
    }

    let v_base = v.as_mut_ptr();
    let mut buf = Vec::<T>::with_capacity(len);

    // Declared after `buf`, so that it is dropped before it.
    let mut state = MergeState {
        v: v_base,
        len,
        src: v_base,
        dst: buf.as_mut_ptr(),
        out: 0,
        a: 0..0,
        b: 0..0,
    };

    let mut width = BLOCK;
    while width < len {
        for start in (0..len).step_by(2 * width) {
            let mid = (start + width).min(len);
            let end = (mid + width).min(len);

            state.a = start..mid;
            state.b = mid..end;

            merge_runs(&mut state, is_less);
        }

        mem::swap(&mut state.src, &mut state.dst);
        state.out = 0;
        state.a = 0..0;
        state.b = 0..0;
        width *= 2;
    }

    // Dropping `state` moves the result back into `v` if it ended up in `buf`.
}

/// Tracks where the elements are during a merge pass from `src` to `dst`, and moves all of them
/// into `v` on drop. Be it because the sort is done, or because `is_less` panicked.
///
/// The elements are in `dst[..out]`, `src[a]`, `src[b]` and `src[b.end..len]`.
struct MergeState<T> {
    v: *mut T,
    len: usize,
    src: *mut T,
    dst: *mut T,
    out: usize,
    a: Range<usize>,
    b: Range<usize>,
}

impl<T> Drop for MergeState<T> {
    fn drop(&mut self) {
        if self.out == 0 && self.src == self.v {
            // Everything is already in place.
            return;
        }

        // SAFETY: By the type invariant the ranges in `src` hold exactly the `len - out` elements
        // missing in `dst`. `src` and `dst` are distinct allocations and one of them is `v`.
        unsafe {
            let mut out = self.out;
            for range in [self.a.clone(), self.b.clone(), self.b.end..self.len] {
                let range_src = self.src.add(range.start);
                ptr::copy_nonoverlapping(range_src, self.dst.add(out), range.len());
                out += range.len();
            }

            if self.dst != self.v {
                ptr::copy_nonoverlapping(self.dst, self.v, self.len);
            }
        }
    }
}

impl<T> MergeState<T> {
    /// The parts of both runs that have not been merged yet.
    #[inline(always)]
    fn unmerged(&self) -> (&[T], &[T]) {
        // SAFETY: By the type invariant both ranges are valid and initialized in `src`.
        unsafe {
            (
                slice::from_raw_parts(self.src.add(self.a.start), self.a.len()),
                slice::from_raw_parts(self.src.add(self.b.start), self.b.len()),
            )
        }
    }

    /// Moves the next `from_a` elements of `a` and `from_b` elements of `b` to the output, and
    /// merges them there.
    ///
    /// # Safety
    ///
    /// `from_a` and `from_b` must not exceed what is left of their run, and add up to at most
    /// `SEGMENT`.
    #[inline(always)]
    unsafe fn merge_next<F: FnMut(&T, &T) -> bool>(
        &mut self,
        from_a: usize,
        from_b: usize,
        is_less: &mut F,
    ) {
        // SAFETY: By the type invariant `a` and `b` are valid ranges of `src`, and `dst` has room
        // for all their elements after `out`.
        unsafe {
            let a = self.src.add(self.a.start);
            let b = self.src.add(self.b.start);
            let dst = self.dst.add(self.out);

            // PANIC SAFETY: `merge_segment` first moves the elements to `dst` and only then calls
            // `is_less`, at which point they have to be accounted for as output. The network only
            // ever swaps elements in `dst`.
            self.a.start += from_a;
            self.b.start += from_b;
            self.out += from_a + from_b;

            merge_segment(a, from_a, b, from_b, dst, is_less);
        }
    }
}

/// Merges the runs `src[a]` and `src[b]` into `dst`, starting at `out`.
///
/// Not inlined, `sort` is large and optimizing the hot merge loop as part of it gives worse code.
#[inline(never)]
fn merge_runs<T, F: FnMut(&T, &T) -> bool>(state: &mut MergeState<T>, is_less: &mut F) {
    if state.b.is_empty() {
        // The last run of a pass can end up without a partner.
        let a_len = state.a.len();
        // SAFETY: The state invariant makes `a` a valid range of `src`, and leaves room for it in
        // `dst` after `out`.
        unsafe {
            let a = state.src.add(state.a.start);
            ptr::copy_nonoverlapping(a, state.dst.add(state.out), a_len);
        }
        state.a.start += a_len;
        state.out += a_len;
        return;
    }

    loop {
        let (a, b) = state.unmerged();
        let remaining = a.len() + b.len();
        if remaining == 0 {
            return;
        }

        let (from_a, from_b) = if remaining > SEGMENT {
            let from_a = split(a, b, is_less);
            (from_a, SEGMENT - from_a)
        } else {
            (a.len(), b.len())
        };

        // SAFETY: `split` guarantees that its result does not exceed either run.
        unsafe { state.merge_next(from_a, from_b, is_less) };
    }
}

/// Returns how many of the `SEGMENT` smallest elements in the sorted `a` and `b` are in `a`. Requires
/// `a.len() + b.len() > SEGMENT`. The result `n` always fulfills `n <= a.len()` and
/// `SEGMENT - n <= b.len()`.
///
/// The next `SEGMENT` elements of `a` ascending, followed by those of `b` descending, are
/// bitonic. A half-cleaner compares `a[i]` with `b[SEGMENT - 1 - i]`, the smaller ones are the
/// next `SEGMENT` outputs.
///
/// The outputs taken from `a` are a prefix of it, and the same is true for `b`. So counting them
/// is enough. Taking that many elements, instead of the ones that won their comparison, retains
/// the original set of elements even if `is_less` is not a strict weak ordering.
#[inline(always)]
fn split<T, F: FnMut(&T, &T) -> bool>(a: &[T], b: &[T], is_less: &mut F) -> usize {
    // Counts how many comparisons in `start..end` are won by `a`.
    let mut count_a = |start: usize, end: usize| {
        let mut count = 0;
        for i in start..end {
            // SAFETY: `i < end <= a.len()` and `SEGMENT - 1 - i < SEGMENT - start <= b.len()`.
            let b_is_less =
                unsafe { is_less(b.get_unchecked(SEGMENT - 1 - i), a.get_unchecked(i)) };
            count += !b_is_less as usize;
        }
        count
    };

    if a.len() >= SEGMENT && b.len() >= SEGMENT {
        count_a(0, SEGMENT)
    } else {
        // Missing elements are thought of as +infinity and always lose. The first `start`
        // elements of `a` have no counterpart in `b`, those after `end` do not exist.
        //
        // `a.len() + b.len() > SEGMENT` implies `start <= end`. The result is in `start..=end`,
        // which is the required range.
        let start = SEGMENT.saturating_sub(b.len());
        let end = SEGMENT.min(a.len());
        start + count_a(start, end)
    }
}

/// Merges the sorted `a[..a_len]` and `b[..b_len]` into `dst` with a bitonic merger. All elements are
/// moved into `dst` before `is_less` is called.
///
/// # Safety
///
/// `a_len + b_len <= SEGMENT`, `a` and `b` must be valid for reads of their length, and `dst` must be
/// valid for `a_len + b_len` reads and writes and overlap with neither.
#[inline(always)]
unsafe fn merge_segment<T, F: FnMut(&T, &T) -> bool>(
    a: *const T,
    a_len: usize,
    b: *const T,
    b_len: usize,
    dst: *mut T,
    is_less: &mut F,
) {
    let len = a_len + b_len;

    // Give the compiler a version with a constant length that it can unroll.
    // SAFETY: Same requirements as this function.
    unsafe {
        if len == SEGMENT {
            bitonic_merge(a, b, b_len, dst, SEGMENT, is_less);
        } else {
            bitonic_merge(a, b, b_len, dst, len, is_less);
        }
    }
}

/// # Safety
///
/// See `merge_segment`, with `len` as `a_len + b_len`.
#[inline(always)]
unsafe fn bitonic_merge<T, F: FnMut(&T, &T) -> bool>(
    a: *const T,
    b: *const T,
    b_len: usize,
    dst: *mut T,
    len: usize,
    is_less: &mut F,
) {
    // SAFETY: See `merge_segment`, both comparator positions are less than `len`.
    unsafe {
        // `b` descending followed by `a` ascending is bitonic. It remains bitonic if missing
        // elements are thought of as +infinity at the end. The comparators put the larger value at
        // the higher index, so they stay there and comparators that involve them can be skipped.
        for i in 0..len {
            let elem = if i < b_len {
                b.add(b_len - 1 - i)
            } else {
                a.add(i - b_len)
            };
            ptr::copy_nonoverlapping(elem, dst.add(i), 1);
        }

        let mut half = SEGMENT / 2;
        while half > 0 {
            for start in (0..SEGMENT).step_by(2 * half) {
                for i in start..start + half {
                    if i + half < len {
                        swap_if_less(dst, i, i + half, is_less);
                    }
                }
            }
            half /= 2;
        }
    }
}

/// Sorts a block of at most `BLOCK` elements.
#[inline(always)]
fn sort_block<T, F: FnMut(&T, &T) -> bool>(block: &mut [T], is_less: &mut F) {
    let len = block.len();
    let base = block.as_mut_ptr();

    // SAFETY: The comparators of `sorting(n)` only access positions less than `n`.
    unsafe {
        if len == BLOCK {
            const { &SortingNetwork::sorting(BLOCK) }.run(base, is_less);
        } else {
            SORTING_NETWORKS[len].run(base, is_less);
        }
    }
}

/// Sorting networks for all lengths up to `BLOCK`.
static SORTING_NETWORKS: [SortingNetwork; BLOCK + 1] = {
    let mut networks = [SortingNetwork::new(); BLOCK + 1];
    let mut len = 0;
    while len <= BLOCK {
        networks[len] = SortingNetwork::sorting(len);
        len += 1;
    }
    networks
};

/// Large enough for the network that sorts `BLOCK` elements.
const MAX_COMPARATORS: usize = 191;

/// A fixed sequence of compare-exchanges that sorts up to `BLOCK` elements, generated at compile time.
#[derive(Clone, Copy)]
struct SortingNetwork {
    /// The smaller value goes to the first position, the larger one to the second.
    comparators: [(u8, u8); MAX_COMPARATORS],
    len: usize,
}

impl SortingNetwork {
    const fn new() -> Self {
        Self {
            comparators: [(0, 0); MAX_COMPARATORS],
            len: 0,
        }
    }

    const fn push(&mut self, min_pos: u8, max_pos: u8) {
        self.comparators[self.len] = (min_pos, max_pos);
        self.len += 1;
    }

    /// Batcher's odd-even merge sort for `n` elements.
    const fn sorting(n: usize) -> Self {
        let mut network = Self::new();

        let mut p = 1;
        while p < n {
            let mut k = p;
            while k >= 1 {
                let mut j = k % p;
                while j + k < n {
                    let mut i = j;
                    while i < j + k && i + k < n {
                        if i / (2 * p) == (i + k) / (2 * p) {
                            network.push(i as u8, (i + k) as u8);
                        }
                        i += 1;
                    }
                    j += 2 * k;
                }
                k /= 2;
            }
            p *= 2;
        }

        network
    }

    /// # Safety
    ///
    /// `base` must be valid for reads and writes at every position used by the comparators.
    #[inline(always)]
    unsafe fn run<T, F: FnMut(&T, &T) -> bool>(&self, base: *mut T, is_less: &mut F) {
        let mut i = 0;
        while i < self.len {
            let (min_pos, max_pos) = self.comparators[i];
            // SAFETY: Guaranteed by the caller.
            unsafe { swap_if_less(base, min_pos as usize, max_pos as usize, is_less) };
            i += 1;
        }
    }
}

/// Swap two values in the slice pointed to by `v_base` at the position `a_pos` and `b_pos` if the
/// value at position `b_pos` is less than the one at position `a_pos`.
unsafe fn swap_if_less<T, F>(v_base: *mut T, a_pos: usize, b_pos: usize, is_less: &mut F)
where
    F: FnMut(&T, &T) -> bool,
{
    // SAFETY: the caller must guarantee that `a` and `b` each added to `v_base` yield valid
    // pointers into `v_base`, and are properly aligned, and part of the same allocation.

    let v_a = v_base.add(a_pos);
    let v_b = v_base.add(b_pos);

    // PANIC SAFETY: if is_less panics, no scratch memory was created and the slice should still be
    // in a well defined state, without duplicates.

    // Important to only swap if it is more and not if it is equal. is_less should return false for
    // equal, so we don't swap.
    let should_swap = is_less(&*v_b, &*v_a);

    // This is a branchless version of swap if.
    // The equivalent code with a branch would be:
    //
    // if should_swap {
    //     ptr::swap(left, right, 1);
    // }

    // The goal is to generate cmov instructions here.
    let left_swap = if should_swap { v_b } else { v_a };
    let right_swap = if should_swap { v_a } else { v_b };

    let right_swap_tmp = ManuallyDrop::new(ptr::read(right_swap));
    ptr::copy(left_swap, v_a, 1);
    ptr::copy_nonoverlapping(&*right_swap_tmp, v_b, 1);
}
