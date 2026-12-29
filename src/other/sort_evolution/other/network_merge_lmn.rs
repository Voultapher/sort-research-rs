//! Load-capped merge-path network sort.
//!
//! A bottom-up merge sort that spends nearly all its comparisons in fixed comparator networks:
//!
//! - Blocks of `BLOCK` elements are sorted with Batcher's odd-even merge sort network.
//! - Runs are merged pairwise, each merge is cut into output segments of `SEGMENT` elements.
//! - The segments are found top-down. First a merge-path binary search finds the split in the middle of
//!   the output, and then recursively those in both halves, where each search is confined by the splits
//!   already known.
//! - The elements of a segment are gathered in the output and merged there by Batcher's odd-even merge.
//!   There is one network for each way to split a segment.
//!
//! Searches at the same recursion depth look at disjoint parts of the runs. This limits how often a
//! single element is compared by a merge to once per recursion depth, plus the depth of the network.
//! Going from left to right instead, a run that doesn't advance has its first elements compared again
//! for every segment.

use std::cmp::Ordering;
use std::hint;
use std::mem::{self, ManuallyDrop, SizedTypeProperties};
use std::ops::Range;
use std::ptr;
use std::slice;

sort_impl!("rust_network_merge_lmn_unstable");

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

/// Length of the output segments.
const SEGMENT: usize = 7;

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

    let (a, b) = state.unmerged();
    let (a_len, b_len) = (a.len(), b.len());
    // SAFETY: These are the lengths of the runs.
    unsafe { merge_top_down(state, a_len, b_len, is_less) };
}

/// Merges the next `a_len` and `b_len` elements of the runs.
///
/// # Safety
///
/// `a_len` and `b_len` must not exceed what is left of their run.
unsafe fn merge_top_down<T, F: FnMut(&T, &T) -> bool>(
    state: &mut MergeState<T>,
    a_len: usize,
    b_len: usize,
    is_less: &mut F,
) {
    let len = a_len + b_len;

    // SAFETY: `merge_path_split` guarantees that `left_a <= a_len` and `left_len - left_a <= b_len`.
    // The first call merges exactly the elements left of the split, which leaves the ones right of it
    // as the next elements of the runs for the second call.
    unsafe {
        if len <= SEGMENT {
            state.merge_next(a_len, b_len, is_less);
            return;
        }

        // Only the very last segment of a merge can be shorter than the others.
        let left_len = len.div_ceil(SEGMENT) / 2 * SEGMENT;

        let (a, b) = state.unmerged();
        let left_a = merge_path_split(
            a.get_unchecked(..a_len),
            b.get_unchecked(..b_len),
            left_len,
            is_less,
        );
        let left_b = left_len - left_a;

        merge_top_down(state, left_a, left_b, is_less);
        merge_top_down(state, a_len - left_a, b_len - left_b, is_less);
    }
}

/// Finds the split with a binary search along the merge path.
///
/// Returns how many of the `len` smallest elements in the sorted `a` and `b` are in `a`. Requires
/// `a.len() + b.len() >= len`. The result `n` always fulfills `n <= a.len()` and
/// `len - n <= b.len()`, even if `is_less` is not a strict weak ordering.
#[inline(always)]
fn merge_path_split<T, F: FnMut(&T, &T) -> bool>(
    a: &[T],
    b: &[T],
    len: usize,
    is_less: &mut F,
) -> usize {
    debug_assert!(a.len() + b.len() >= len);

    // The result is in `lo..=lo + size`.
    let mut lo = len.saturating_sub(b.len());
    let mut size = len.min(a.len()) - lo;

    while size > 0 {
        let half = size.div_ceil(2);
        let mid = lo + half;

        // SAFETY: `len - b.len() <= lo < mid <= lo + size <= min(len, a.len())`. The upper bound
        // never grows and the lower one never shrinks, regardless of what `is_less` returns.
        let b_is_less = unsafe { is_less(b.get_unchecked(len - mid), a.get_unchecked(mid - 1)) };

        // Which way the search goes is a coin toss, avoid branching on it.
        lo = hint::select_unpredictable(b_is_less, lo, mid);
        size = hint::select_unpredictable(b_is_less, half - 1, size - half);
    }

    lo
}

/// Merges the sorted `a[..a_len]` and `b[..b_len]` into `dst` with an odd-even merge network. All
/// elements are moved into `dst` before `is_less` is called.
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
    // SAFETY: Guaranteed by the caller.
    unsafe {
        if a_len + b_len != SEGMENT {
            return MERGE_NETWORKS[a_len][b_len].merge(a, b, dst, is_less);
        }

        match a_len {
            0 => merge_full_segment::<0, T, F>(a, b, dst, is_less),
            1 => merge_full_segment::<1, T, F>(a, b, dst, is_less),
            2 => merge_full_segment::<2, T, F>(a, b, dst, is_less),
            3 => merge_full_segment::<3, T, F>(a, b, dst, is_less),
            4 => merge_full_segment::<4, T, F>(a, b, dst, is_less),
            5 => merge_full_segment::<5, T, F>(a, b, dst, is_less),
            6 => merge_full_segment::<6, T, F>(a, b, dst, is_less),
            7 => merge_full_segment::<7, T, F>(a, b, dst, is_less),
            _ => unreachable!(),
        }
    }
}

/// Merges a full segment with a network known at compile time.
///
/// Not inlined, because the instances only differ in constants. Once they are part of the same
/// function the compiler can fold them into one loop over a lookup table, instead of unrolling each
/// network.
///
/// # Safety
///
/// See `merge_segment`, with `A_LEN` and `SEGMENT - A_LEN` as lengths.
#[inline(never)]
unsafe fn merge_full_segment<const A_LEN: usize, T, F: FnMut(&T, &T) -> bool>(
    a: *const T,
    b: *const T,
    dst: *mut T,
    is_less: &mut F,
) {
    // SAFETY: Guaranteed by the caller.
    unsafe {
        const { &MergeNetwork::new(A_LEN, SEGMENT - A_LEN) }.merge(a, b, dst, is_less);
    }
}

/// Merge networks for all `[a_len][b_len]` with `a_len + b_len <= SEGMENT`.
static MERGE_NETWORKS: [[MergeNetwork; SEGMENT + 1]; SEGMENT + 1] = {
    let mut networks = [[MergeNetwork::new(0, 0); SEGMENT + 1]; SEGMENT + 1];
    let mut a_len = 0;
    while a_len <= SEGMENT {
        let mut b_len = 0;
        while a_len + b_len <= SEGMENT {
            networks[a_len][b_len] = MergeNetwork::new(a_len, b_len);
            b_len += 1;
        }
        a_len += 1;
    }
    networks
};

#[derive(Clone, Copy)]
struct MergeNetwork {
    a_len: usize,
    b_len: usize,
    /// Where to put the elements of `a` followed by those of `b`, for the output of the network to
    /// be in order.
    positions: [u8; SEGMENT],
    network: Network<8>,
}

impl MergeNetwork {
    const fn new(a_len: usize, b_len: usize) -> Self {
        // Build the network with the elements of `a` followed by those of `b` as input.
        let mut a = [0; SEGMENT];
        let mut b = [0; SEGMENT];
        let mut i = 0;
        while i < a_len {
            a[i] = i as u8;
            i += 1;
        }
        while i < a_len + b_len {
            b[i - a_len] = i as u8;
            i += 1;
        }

        let mut network = Network::new();
        let order = odd_even_merge(&mut network, a, a_len, b, b_len);

        // For sizes other than powers of two its outputs are not in order. Rename the positions
        // such that they are, instead of permuting the output.
        let mut positions = [0; SEGMENT];
        let mut i = 0;
        while i < a_len + b_len {
            positions[order[i] as usize] = i as u8;
            i += 1;
        }

        let mut i = 0;
        while i < network.len {
            let (min_pos, max_pos) = network.comparators[i];
            network.comparators[i] = (positions[min_pos as usize], positions[max_pos as usize]);
            i += 1;
        }

        Self {
            a_len,
            b_len,
            positions,
            network,
        }
    }

    /// # Safety
    ///
    /// See `merge_segment`, with the lengths this network was built for.
    #[inline(always)]
    unsafe fn merge<T, F: FnMut(&T, &T) -> bool>(
        &self,
        a: *const T,
        b: *const T,
        dst: *mut T,
        is_less: &mut F,
    ) {
        // SAFETY: `positions` is a permutation of `0..a_len + b_len`, and the comparators only use
        // those positions.
        unsafe {
            for i in 0..self.a_len {
                let pos = self.positions[i] as usize;
                ptr::copy_nonoverlapping(a.add(i), dst.add(pos), 1);
            }
            for i in 0..self.b_len {
                let pos = self.positions[self.a_len + i] as usize;
                ptr::copy_nonoverlapping(b.add(i), dst.add(pos), 1);
            }

            self.network.run(dst, is_less);
        }
    }
}

/// Batcher's odd-even merge for arbitrary lengths.
///
/// `a` and `b` contain the positions of the sorted inputs. Returns the positions that hold the
/// merged output, in order.
const fn odd_even_merge<const N: usize>(
    network: &mut Network<N>,
    a: [u8; SEGMENT],
    a_len: usize,
    b: [u8; SEGMENT],
    b_len: usize,
) -> [u8; SEGMENT] {
    if a_len == 0 {
        return b;
    }
    if b_len == 0 {
        return a;
    }

    let mut merged = [0; SEGMENT];

    if a_len == 1 && b_len == 1 {
        network.push(a[0], b[0]);
        merged[0] = a[0];
        merged[1] = b[0];
        return merged;
    }

    // Merge the elements at even and odd indices separately.
    let even = odd_even_merge(
        network,
        every_second(a, 0),
        a_len.div_ceil(2),
        every_second(b, 0),
        b_len.div_ceil(2),
    );
    let odd = odd_even_merge(
        network,
        every_second(a, 1),
        a_len / 2,
        every_second(b, 1),
        b_len / 2,
    );
    let even_len = a_len.div_ceil(2) + b_len.div_ceil(2);
    let odd_len = a_len / 2 + b_len / 2;

    // Interleaved, only neighbors can be out of order. If both lengths are odd there are two more
    // even than odd elements, the last one is already in place.
    let mut i = 0;
    let mut out = 0;
    while i < even_len {
        merged[out] = even[i];
        out += 1;
        if i < odd_len {
            merged[out] = odd[i];
            out += 1;
        }
        i += 1;
    }

    let mut i = 1;
    while i <= odd_len && i < even_len {
        network.push(odd[i - 1], even[i]);
        i += 1;
    }

    merged
}

const fn every_second(positions: [u8; SEGMENT], start: usize) -> [u8; SEGMENT] {
    let mut result = [0; SEGMENT];
    let mut i = 0;
    while start + 2 * i < SEGMENT {
        result[i] = positions[start + 2 * i];
        i += 1;
    }
    result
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

/// Large enough to sort `BLOCK` elements.
type SortingNetwork = Network<191>;

/// A fixed sequence of at most `N` compare-exchanges, generated at compile time.
#[derive(Clone, Copy)]
struct Network<const N: usize> {
    /// The smaller value goes to the first position, the larger one to the second.
    comparators: [(u8, u8); N],
    len: usize,
}

impl<const N: usize> Network<N> {
    const fn new() -> Self {
        Self {
            comparators: [(0, 0); N],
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
