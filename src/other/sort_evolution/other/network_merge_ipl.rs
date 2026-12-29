//! In-place load-capped merge-path sort with network leaves and a small fixed scratch buffer.
//!
//! A bottom-up merge sort. A merge finds the split in the middle of its output with a binary
//! search, and recursively merges both sides, down to leaves that are merged by Batcher's odd-even
//! networks. Merges with a left run that fits into the scratch buffer move it there once. Larger
//! ones move the elements to their side with a rotation.
//!
//! Searches at the same recursion depth look at disjoint elements, and moves need no comparisons.
//! So merging `n` elements compares any one of them at most `log2(n)` times, rounded up. Searches
//! need fewer comparisons than networks, so small leaves keep the total low.

use std::cmp::Ordering;
use std::mem::{self, ManuallyDrop, MaybeUninit};
use std::ptr;
use std::slice;

sort_impl!("rust_network_merge_ipl_unstable");

#[inline]
pub fn sort<T: Ord>(v: &mut [T]) {
    sort_impl(v, &mut |a, b| a.lt(b));
}

#[inline]
pub fn sort_by<T, F: FnMut(&T, &T) -> Ordering>(v: &mut [T], mut compare: F) {
    sort_impl(v, &mut |a, b| compare(a, b) == Ordering::Less);
}

/// Blocks of this length are sorted by a network.
const BLOCK: usize = 32;

/// Up to this length merges are done by a network. Larger leaves are faster if comparisons are
/// cheap,
/// smaller ones need fewer comparisons. Any power of two has the same worst-case per element.
const LEAF: usize = 8;

const SCRATCH_BYTES: usize = 4096;

fn sort_impl<T, F: FnMut(&T, &T) -> bool>(v: &mut [T], is_less: &mut F) {
    let mut scratch = Scratch::new();
    let scratch = scratch.as_slice();

    // The constant length lets the compiler unroll the networks.
    let (blocks, tail) = v.as_chunks_mut::<BLOCK>();
    for block in blocks {
        sort_block(block, is_less);
    }
    sort_block(tail, is_less);

    let mut width = BLOCK;
    while width < v.len() {
        for runs in v.chunks_mut(2 * width) {
            if runs.len() > width {
                merge(runs, width, scratch, is_less);
            }
        }
        width *= 2;
    }
}

/// Merges the sorted `v[..mid]` and `v[mid..]`.
fn merge<T, F: FnMut(&T, &T) -> bool>(
    v: &mut [T],
    mid: usize,
    scratch: &mut [MaybeUninit<T>],
    is_less: &mut F,
) {
    let len = v.len();
    if mid == 0 || mid == len {
        return;
    }
    if mid <= scratch.len() {
        return ScratchMerge::new(v, mid, scratch).merge_next(mid, len - mid, is_less);
    }
    if len <= LEAF {
        return odd_even_merge(v, mid, is_less);
    }

    let (a, b) = v.split_at(mid);
    let (left_a, left_b) = split(a, b, is_less);

    // left_a | right_a | left_b | right_b  ->  left_a | left_b | right_a | right_b
    v[left_a..mid + left_b].rotate_right(left_b);

    let (left, right) = v.split_at_mut(left_a + left_b);
    merge(left, left_a, scratch, is_less);
    merge(right, mid - left_a, scratch, is_less);
}

/// Returns how many elements of the sorted `a` and `b` belong to the left half of their merge.
fn split<T, F: FnMut(&T, &T) -> bool>(a: &[T], b: &[T], is_less: &mut F) -> (usize, usize) {
    // Rounded to full leaves, which keeps the recursion as shallow as possible.
    let half = (a.len() + b.len()).div_ceil(LEAF) / 2 * LEAF;

    let mut lo = half.saturating_sub(b.len());
    let mut hi = half.min(a.len());
    while lo < hi {
        let mid = (lo + hi).div_ceil(2);
        if is_less(&b[half - mid], &a[mid - 1]) {
            hi = mid - 1;
        } else {
            lo = mid;
        }
    }
    (lo, half - lo)
}

/// A merge that has moved the left run to the scratch buffer, and outputs from front to back.
struct ScratchMerge<'a, T> {
    /// What remains of the left run.
    left: &'a [T],
    /// The part of the input without output yet. A gap as long as `left`, and what remains of the
    /// right run.
    rest: &'a mut [T],
}

impl<'a, T> ScratchMerge<'a, T> {
    fn new(v: &'a mut [T], mid: usize, scratch: &'a mut [MaybeUninit<T>]) -> Self {
        let (left, scratch) = (&v[..mid], &mut scratch[..mid]);

        // SAFETY: Both have length `mid`. Dropping `Self` moves the elements back.
        let left = unsafe {
            ptr::copy_nonoverlapping(left.as_ptr(), scratch.as_mut_ptr().cast(), mid);
            slice::from_raw_parts(scratch.as_ptr().cast(), mid)
        };
        Self { left, rest: v }
    }

    /// Merges the next `a` elements of the left run and the next `b` elements of the right run.
    fn merge_next<F: FnMut(&T, &T) -> bool>(&mut self, a: usize, b: usize, is_less: &mut F) {
        if a == 0 || b == 0 {
            self.output(a, b);
            return;
        }

        if a + b > LEAF {
            let right = &self.rest[self.left.len()..];
            let (left_a, left_b) = split(&self.left[..a], &right[..b], is_less);
            self.merge_next(left_a, left_b, is_less);
            self.merge_next(a - left_a, b - left_b, is_less);
            return;
        }

        // The constant lengths let the compiler unroll the networks.
        match (a, b) {
            (1, 7) => odd_even_merge(self.output(1, 7), 1, is_less),
            (2, 6) => odd_even_merge(self.output(2, 6), 2, is_less),
            (3, 5) => odd_even_merge(self.output(3, 5), 3, is_less),
            (4, 4) => odd_even_merge(self.output(4, 4), 4, is_less),
            (5, 3) => odd_even_merge(self.output(5, 3), 5, is_less),
            (6, 2) => odd_even_merge(self.output(6, 2), 6, is_less),
            (7, 1) => odd_even_merge(self.output(7, 1), 7, is_less),
            _ => odd_even_merge(self.output(a, b), a, is_less),
        }
    }

    /// Moves the next `a` elements of the left run, followed by the next `b` elements of the right
    /// run, to the output.
    #[inline(always)]
    fn output(&mut self, a: usize, b: usize) -> &'a mut [T] {
        let gap = self.left.len();
        assert!(a <= gap && b <= self.rest.len() - gap);

        // SAFETY: Checked above that both parts are in bounds. As `a <= gap` the right part moves
        // towards the front, and only overwrites the gap and itself. That leaves a gap of `gap - a`.
        unsafe {
            let out = self.rest.as_mut_ptr();
            ptr::copy(out.add(gap), out.add(a), b);
            ptr::copy_nonoverlapping(self.left.as_ptr(), out, a);
        }

        self.left = &self.left[a..];
        let (out, rest) = mem::take(&mut self.rest).split_at_mut(a + b);
        self.rest = rest;
        out
    }
}

impl<T> Drop for ScratchMerge<'_, T> {
    /// Fills the gap, if a comparison panicked.
    fn drop(&mut self) {
        // SAFETY: `rest` starts with a gap as long as `left`.
        unsafe {
            ptr::copy_nonoverlapping(self.left.as_ptr(), self.rest.as_mut_ptr(), self.left.len());
        }
    }
}

/// Batcher's odd-even merge sort.
#[inline(always)]
fn sort_block<T, F: FnMut(&T, &T) -> bool>(v: &mut [T], is_less: &mut F) {
    let mut width = 1;
    while width < v.len() {
        for runs in v.chunks_mut(2 * width) {
            if runs.len() > width {
                odd_even_merge(runs, width, is_less);
            }
        }
        width *= 2;
    }
}

/// Batcher's odd-even merge of the sorted `v[..mid]` and `v[mid..]`.
///
/// The network merges two halves of equal, power of two length. Other lengths are padded with
/// -infinity in front and +infinity at the end. Padding never moves, so it can be skipped.
#[inline(always)]
fn odd_even_merge<T, F: FnMut(&T, &T) -> bool>(v: &mut [T], mid: usize, is_less: &mut F) {
    let half = mid.max(v.len() - mid).next_power_of_two();
    let pad = half - mid;

    let mut gap = half;
    while gap > 0 {
        let first = gap % half;
        for i in first.max(pad)..pad + v.len() - gap {
            if (i - first) & gap == 0 {
                swap_if_less(v, i - pad, i - pad + gap, is_less);
            }
        }
        gap /= 2;
    }
}

/// Swaps `v[i]` and `v[j]` if `v[j]` is less than `v[i]`, without branching on it.
#[inline(always)]
fn swap_if_less<T, F: FnMut(&T, &T) -> bool>(v: &mut [T], i: usize, j: usize, is_less: &mut F) {
    let (a, b): (*mut T, *mut T) = (&mut v[i], &mut v[j]);

    // SAFETY: Both are valid, and there are no other references to them.
    unsafe {
        let (min, max) = if is_less(&*b, &*a) { (b, a) } else { (a, b) };
        let max = ManuallyDrop::new(ptr::read(max));
        ptr::copy(min, a, 1);
        ptr::copy_nonoverlapping(&*max, b, 1);
    }
}

/// Uninitialized stack memory for as many `T` as fit into `SCRATCH_BYTES`.
#[repr(C)]
struct Scratch<T> {
    _align: [T; 0],
    bytes: [MaybeUninit<u8>; SCRATCH_BYTES],
}

impl<T> Scratch<T> {
    fn new() -> Self {
        Self {
            _align: [],
            bytes: [const { MaybeUninit::uninit() }; SCRATCH_BYTES],
        }
    }

    fn as_slice(&mut self) -> &mut [MaybeUninit<T>] {
        let len = SCRATCH_BYTES / size_of::<T>().max(1);

        // SAFETY: `_align` aligns `bytes` for `T`, and `len` elements fit into it.
        unsafe { slice::from_raw_parts_mut(self.bytes.as_mut_ptr().cast(), len) }
    }
}
