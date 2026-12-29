//! In-place merge-path merge sort with linear leaves.
//!
//! A faster variant of `network_merge_lmn_in_place`, that needs about half the comparisons but
//! allows more of them for any one element.
//!
//! A bottom-up merge sort. A merge finds the split in the middle of its output with a binary
//! search, and recursively merges both sides. Merges that don't fit into the fixed size scratch
//! buffer move the elements to their side with a rotation. Leaves are merged linearly.
//!
//! A linear merge can compare one element with all of the other run. Limiting it to runs of `LEAF`
//! elements limits the comparisons of any one element to `LEAF + log2(n)` per merge.

use std::cmp::Ordering;
use std::mem::{self, ManuallyDrop, MaybeUninit};
use std::ptr;
use std::slice;

sort_impl!("rust_network_merge_lmn_in_place_fast_unstable");

#[inline]
pub fn sort<T: Ord>(v: &mut [T]) {
    sort_impl(v, &mut |a, b| a.lt(b));
}

#[inline]
pub fn sort_by<T, F: FnMut(&T, &T) -> Ordering>(v: &mut [T], mut compare: F) {
    sort_impl(v, &mut |a, b| compare(a, b) == Ordering::Less);
}

const BLOCK: usize = 4;

/// Runs up to this length are merged linearly.
const LEAF: usize = 96;

const SCRATCH_BYTES: usize = 4096;

fn sort_impl<T, F: FnMut(&T, &T) -> bool>(v: &mut [T], is_less: &mut F) {
    let mut scratch = Scratch::new();
    let scratch = scratch.as_slice();

    for block in v.chunks_mut(BLOCK) {
        sort_block(block, is_less);
    }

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
    if mid == 0 || mid == v.len() {
        return;
    }
    if v.len() <= scratch.len() {
        return merge_with_scratch(v, mid, scratch, is_less);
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

/// Moves `v` to the scratch buffer and merges it back.
fn merge_with_scratch<T, F: FnMut(&T, &T) -> bool>(
    v: &mut [T],
    mid: usize,
    scratch: &mut [MaybeUninit<T>],
    is_less: &mut F,
) {
    let len = v.len();
    let scratch = &mut scratch[..len];

    // SAFETY: Both have length `len`. `v` is only used as uninitialized memory until the merge has
    // filled it with all elements, or `restore` has moved them back because a comparison panicked.
    unsafe {
        let v = v.as_mut_ptr();
        ptr::copy_nonoverlapping(v, scratch.as_mut_ptr().cast(), len);
        let elements = slice::from_raw_parts(scratch.as_ptr().cast::<T>(), len);

        let restore = CopyOnDrop {
            src: elements,
            dst: v,
        };
        let (a, b) = elements.split_at(mid);
        merge_into(a, b, slice::from_raw_parts_mut(v.cast(), len), is_less);
        mem::forget(restore);
    }
}

/// Merges the sorted `a` and `b` into `out`.
fn merge_into<T, F: FnMut(&T, &T) -> bool>(
    a: &[T],
    b: &[T],
    out: &mut [MaybeUninit<T>],
    is_less: &mut F,
) {
    if a.len().max(b.len()) <= LEAF {
        return merge_linear(a, b, out, is_less);
    }

    let (left_a, left_b) = split(a, b, is_less);
    let (left_out, right_out) = out.split_at_mut(left_a + left_b);
    merge_into(&a[..left_a], &b[..left_b], left_out, is_less);
    merge_into(&a[left_a..], &b[left_b..], right_out, is_less);
}

/// Merges the sorted `a` and `b` into `out`, from both ends to the middle, without branching on the
/// comparisons.
fn merge_linear<T, F: FnMut(&T, &T) -> bool>(
    a: &[T],
    b: &[T],
    out: &mut [MaybeUninit<T>],
    is_less: &mut F,
) {
    assert!(a.len() + b.len() == out.len());
    let (a_ptr, b_ptr, out) = (a.as_ptr(), b.as_ptr(), out.as_mut_ptr().cast::<T>());

    // What remains of `a` and `b`. The output that remains is `a_lo + b_lo..a_hi + b_hi`.
    let (mut a_lo, mut a_hi) = (0, a.len());
    let (mut b_lo, mut b_hi) = (0, b.len());

    // SAFETY: The loop only looks at the ends of non-empty ranges, which start in bounds and only
    // shrink. If the last element of a run was taken from both ends, everything is copied again.
    unsafe {
        while a_lo < a_hi && b_lo < b_hi {
            let (a_min, a_max) = (a_ptr.add(a_lo), a_ptr.add(a_hi - 1));
            let (b_min, b_max) = (b_ptr.add(b_lo), b_ptr.add(b_hi - 1));

            // Both comparisons have to be done before copying, as they could modify the elements.
            let min_is_b = is_less(&*b_min, &*a_min);
            let max_is_a = is_less(&*b_max, &*a_max);

            let min = if min_is_b { b_min } else { a_min };
            let max = if max_is_a { a_max } else { b_max };
            ptr::copy_nonoverlapping(min, out.add(a_lo + b_lo), 1);
            ptr::copy_nonoverlapping(max, out.add(a_hi + b_hi - 1), 1);

            a_lo += !min_is_b as usize;
            b_lo += min_is_b as usize;
            a_hi -= max_is_a as usize;
            b_hi -= !max_is_a as usize;
        }

        // Only possible if `is_less` is not a strict weak order.
        if a_lo > a_hi || b_lo > b_hi {
            (a_lo, a_hi, b_lo, b_hi) = (0, a.len(), 0, b.len());
        }

        ptr::copy_nonoverlapping(a_ptr.add(a_lo), out.add(a_lo + b_lo), a_hi - a_lo);
        ptr::copy_nonoverlapping(b_ptr.add(b_lo), out.add(a_hi + b_lo), b_hi - b_lo);
    }
}

/// Sorts up to `BLOCK` elements with a network.
fn sort_block<T, F: FnMut(&T, &T) -> bool>(v: &mut [T], is_less: &mut F) {
    for (i, j) in [(0, 1), (2, 3), (0, 2), (1, 3), (1, 2)] {
        if j < v.len() {
            swap_if_less(v, i, j, is_less);
        }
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

struct CopyOnDrop<'a, T> {
    src: &'a [T],
    dst: *mut T,
}

impl<T> Drop for CopyOnDrop<'_, T> {
    fn drop(&mut self) {
        // SAFETY: Whoever creates this has to ensure that `dst` is valid for `src.len()` writes.
        unsafe { ptr::copy_nonoverlapping(self.src.as_ptr(), self.dst, self.src.len()) }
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
