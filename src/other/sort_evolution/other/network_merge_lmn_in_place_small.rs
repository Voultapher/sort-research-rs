//! In-place merge-path merge sort without scratch memory and without unsafe code.
//!
//! A smaller variant of `network_merge_lmn_in_place_fast`, that merges with the help of a few
//! elements of the input instead of a scratch buffer. A merge swaps its runs with these elements,
//! and then swaps the runs back in sorted order. So `v` always contains all elements, and it doesn't
//! matter how large they are.
//!
//! Between `2 * sqrt(n)` and `4 * sqrt(n)` elements are set aside for that. The others are sorted
//! by a bottom-up merge sort. At the end the elements set aside are sorted the same way, and merged
//! only with rotations.

use std::cmp::Ordering;
use std::hint::select_unpredictable;
use std::slice;

// use ipnsort::smallsort::UnstableSmallSortTypeImpl;

sort_impl!("rust_network_merge_lmn_in_place_small_unstable");

#[inline]
pub fn sort<T: Ord>(v: &mut [T]) {
    sort_impl(v, &mut |a, b| a.lt(b));
}

#[inline]
pub fn sort_by<T, F: FnMut(&T, &T) -> Ordering>(v: &mut [T], mut compare: F) {
    sort_impl(v, &mut |a, b| compare(a, b) == Ordering::Less);
}

/// Up to this length insertion sort is used for the whole input. Has to be at least 16, so that not
/// all elements are set aside.
const SMALL: usize = 32;

const BLOCK: usize = 26;

/// Runs up to this length are merged linearly, which limits the comparisons of any one element.
const LEAF: usize = 96;

fn sort_impl<T, F: FnMut(&T, &T) -> bool>(v: &mut [T], is_less: &mut F) {
    let len = v.len();
    if len <= SMALL {
        insertion_sort(v, is_less);
        // T::small_sort(v, is_less);
        return;
    }

    let aside_len = 4 << (len.ilog2() / 2);
    let (aside, rest) = v.split_at_mut(aside_len);

    for block in rest.chunks_mut(BLOCK) {
        insertion_sort(block, is_less);
        // T::small_sort(block, is_less);
    }

    let mut width = BLOCK;
    while width < rest.len() {
        for runs in rest.chunks_mut(2 * width) {
            merge(runs, width, aside, is_less);
        }
        width *= 2;
    }

    sort_impl(aside, is_less);
    merge(v, aside_len, &mut [], is_less);
}

#[inline(never)]
fn insertion_sort<T, F: FnMut(&T, &T) -> bool>(v: &mut [T], is_less: &mut F) {
    for end in 1..v.len() {
        let mut i = end;
        while i > 0 && is_less(&v[i], &v[i - 1]) {
            v.swap(i, i - 1);
            i -= 1;
        }
    }
}

/// Merges the sorted `v[..mid]` and `v[mid..]`. The order of `aside` changes.
#[inline(never)]
fn merge<T, F: FnMut(&T, &T) -> bool>(v: &mut [T], mid: usize, aside: &mut [T], is_less: &mut F) {
    if mid == 0 || mid >= v.len() {
        return;
    }
    if let Some(aside) = aside.get_mut(..v.len()) {
        swap_slices(v, aside);
        let (a, b) = aside.split_at_mut(mid);
        return merge_into(a, b, v, is_less);
    }

    let (a, b) = v.split_at(mid);
    let (left_a, left_b) = split(a, b, is_less);

    // left_a | right_a | left_b | right_b  ->  left_a | left_b | right_a | right_b
    rotate(&mut v[left_a..mid + left_b], mid - left_a);

    let (left, right) = v.split_at_mut(left_a + left_b);
    merge(left, left_a, aside, is_less);
    merge(right, mid - left_a, aside, is_less);
}

/// Returns how many elements of the sorted `a` and `b` belong to the left half of their merge.
#[inline(never)]
fn split<T, F: FnMut(&T, &T) -> bool>(a: &[T], b: &[T], is_less: &mut F) -> (usize, usize) {
    let half = (a.len() + b.len()) / 2;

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

/// Merges the sorted `a` and `b` into `out`, by swapping them with the elements there.
fn merge_into<T, F: FnMut(&T, &T) -> bool>(
    a: &mut [T],
    b: &mut [T],
    out: &mut [T],
    is_less: &mut F,
) {
    if a.len().max(b.len()) <= LEAF {
        return merge_linear(a, b, out, is_less);
    }

    let (left_a, left_b) = split(a, b, is_less);
    let (a, right_a) = a.split_at_mut(left_a);
    let (b, right_b) = b.split_at_mut(left_b);
    let (out, right_out) = out.split_at_mut(left_a + left_b);
    merge_into(a, b, out, is_less);
    merge_into(right_a, right_b, right_out, is_less);
}

/// Like `merge_into`, but from both ends to the middle, without branching on the comparisons.
fn merge_linear<T, F: FnMut(&T, &T) -> bool>(
    a: &mut [T],
    b: &mut [T],
    out: &mut [T],
    is_less: &mut F,
) {
    let mut out = out.iter_mut();

    // What remains of `a` and `b`. Checking the upper ends avoids bounds checks in the loop.
    let (mut a_lo, mut a_hi) = (0, a.len());
    let (mut b_lo, mut b_hi) = (0, b.len());
    while a_lo < a_hi && a_hi <= a.len() && b_lo < b_hi && b_hi <= b.len() {
        let min_is_b = is_less(&b[b_lo], &a[a_lo]);
        let max_is_a = is_less(&b[b_hi - 1], &a[a_hi - 1]);

        let (Some(out_min), Some(out_max)) = (out.next(), out.next_back()) else {
            break;
        };
        let min = select_unpredictable(min_is_b, &mut b[b_lo], &mut a[a_lo]);
        swap(min, out_min);
        let max = select_unpredictable(max_is_a, &mut a[a_hi - 1], &mut b[b_hi - 1]);
        swap(max, out_max);

        a_lo += !min_is_b as usize;
        b_lo += min_is_b as usize;
        a_hi -= max_is_a as usize;
        b_hi -= !max_is_a as usize;
    }

    // If `is_less` is not a strict weak order, `lo` can be larger than `hi`.
    let rest = if a_lo < a_hi {
        &mut a[a_lo..a_hi]
    } else {
        &mut b[b_lo..b_hi.max(b_lo)]
    };
    swap_slices(rest, out.into_slice());
}

/// Swaps the places of `v[..mid]` and `v[mid..]`.
fn rotate<T>(mut v: &mut [T], mut mid: usize) {
    while mid > 0 && mid < v.len() {
        let (a, b) = v.split_at_mut(mid);
        if a.len() <= b.len() {
            // Moves the start of `b` to its final place.
            swap_slices(a, b);
            v = b;
        } else {
            // Moves the end of `a` to its final place.
            mid -= b.len();
            swap_slices(&mut a[mid..], b);
            v = a;
        }
    }
}

/// Swaps the elements of `a` and `b`, up to the length of the shorter one.
#[inline(never)]
fn swap_slices<T>(a: &mut [T], b: &mut [T]) {
    let len = a.len().min(b.len());
    a[..len].swap_with_slice(&mut b[..len]);
}

/// Unlike `mem::swap` this never puts a whole `T` on the stack, not even in unoptimized builds.
#[inline(always)]
fn swap<T>(a: &mut T, b: &mut T) {
    slice::from_mut(a).swap_with_slice(slice::from_mut(b));
}
