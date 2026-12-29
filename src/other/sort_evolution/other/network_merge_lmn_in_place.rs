//! In-place load-capped merge-path network sort.
//!
//! A bottom-up merge sort. A merge finds the split in the middle of its output with a binary search,
//! moves the elements to their side with a rotation, and recursively merges both sides. Blocks and
//! small merges are done by Batcher's odd-even merge networks.
//!
//! Searches at the same recursion depth look at disjoint elements, and rotations need no comparisons.
//! So a merge compares any one element at most once per recursion depth, plus the depth of a network.

use std::cmp::Ordering;
use std::mem::ManuallyDrop;
use std::ptr;

// use ipnsort::smallsort::UnstableSmallSortTypeImpl;

sort_impl!("rust_network_merge_lmn_in_place_unstable");

#[inline]
pub fn sort<T: Ord>(v: &mut [T]) {
    sort_impl(v, &mut |a, b| a.lt(b));
}

#[inline]
pub fn sort_by<T, F: FnMut(&T, &T) -> Ordering>(v: &mut [T], mut compare: F) {
    sort_impl(v, &mut |a, b| compare(a, b) == Ordering::Less);
}

/// Up to this length networks are used for sorting and merging. A power of two keeps the recursion of
/// the merges as shallow as possible.
const BLOCK: usize = 32;

fn sort_impl<T, F: FnMut(&T, &T) -> bool>(v: &mut [T], is_less: &mut F) {
    for block in v.chunks_mut(BLOCK) {
        sort_block(block, is_less);
        // T::small_sort(block, is_less);
    }

    let mut width = BLOCK;
    while width < v.len() {
        for runs in v.chunks_mut(2 * width) {
            if runs.len() > width {
                merge(runs, width, is_less);
            }
        }
        width *= 2;
    }
}

/// Merges the sorted `v[..mid]` and `v[mid..]`.
fn merge<T, F: FnMut(&T, &T) -> bool>(v: &mut [T], mid: usize, is_less: &mut F) {
    let len = v.len();
    if mid == 0 || mid == len {
        return;
    }
    if len <= BLOCK {
        odd_even_merge(v, mid, is_less);
        // T::small_sort(v, is_less);
        return;
    }

    // The middle of the output, rounded to full blocks.
    let half = len.div_ceil(BLOCK) / 2 * BLOCK;

    let (a, b) = v.split_at(mid);
    let left_a = merge_path(a, b, half, is_less);
    let left_b = half - left_a;

    // left_a | right_a | left_b | right_b  ->  left_a | left_b | right_a | right_b
    v[left_a..mid + left_b].rotate_right(left_b);

    let (left, right) = v.split_at_mut(half);
    merge(left, left_a, is_less);
    merge(right, mid - left_a, is_less);
}

/// Returns how many of the `len` smallest elements in the sorted `a` and `b` are in `a`.
fn merge_path<T, F: FnMut(&T, &T) -> bool>(a: &[T], b: &[T], len: usize, is_less: &mut F) -> usize {
    let mut lo = len.saturating_sub(b.len());
    let mut hi = len.min(a.len());
    while lo < hi {
        let mid = (lo + hi).div_ceil(2);
        if is_less(&b[len - mid], &a[mid - 1]) {
            hi = mid - 1;
        } else {
            lo = mid;
        }
    }
    lo
}

/// Batcher's odd-even merge sort.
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
