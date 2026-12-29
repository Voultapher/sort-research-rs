//! Ad-hoc generated bitonic sorting network.

use std::{cmp::Ordering, mem::ManuallyDrop, ptr};

sort_impl!("rust_bitonic_unstable");

#[inline]
pub fn sort<T: Ord>(v: &mut [T]) {
    sort_impl(v, &mut |a, b| a.cmp(b) == Ordering::Less);
}

#[inline]
pub fn sort_by<T, F: FnMut(&T, &T) -> std::cmp::Ordering>(v: &mut [T], mut compare: F) {
    sort_impl(v, &mut |a, b| compare(a, b) == Ordering::Less);
}

/// Sorts `a` in ascending order with O(n log^2 n) compare-exchanges.
pub fn sort_impl<T, F: FnMut(&T, &T) -> bool>(v: &mut [T], is_less: &mut F) {
    let size = v.len().next_power_of_two();
    sort_block(v, size, is_less);
}

/// Block length at which recursion stops and an unrollable loop takes over.
const BASE: usize = 16;

// /// Smaller value goes to `lo`, larger to `hi`.
// #[inline(always)]
// fn compare_exchange<T: Ord + Copy>(lo: &mut T, hi: &mut T) {
//     let (x, y) = (*lo, *hi);
//     *lo = x.min(y);
//     *hi = x.max(y);
// }

/// Merges each bitonic run of length `size` inside a full base block.
#[inline(always)]
fn merge_base<T, F: FnMut(&T, &T) -> bool>(v: &mut [T; BASE], size: usize, is_less: &mut F) {
    let mut half = size / 2;
    let v_base = v.as_mut_ptr();
    while half > 0 {
        for start in (0..BASE).step_by(2 * half) {
            for i in start..start + half {
                unsafe {
                    swap_if_less(v_base, i, i + half, is_less);
                }
            }
        }
        half /= 2;
    }
}

/// Sorts a full base block, using the same comparators as the recursion.
#[inline(always)]
fn sort_base<T, F: FnMut(&T, &T) -> bool>(v: &mut [T; BASE], is_less: &mut F) {
    let mut size = 2;
    while size <= BASE {
        // Derived anew each iteration, `merge_base` reborrows `v` and invalidates prior pointers.
        let v_base = v.as_mut_ptr();
        for start in (0..BASE).step_by(size) {
            for i in 0..size / 2 {
                unsafe {
                    swap_if_less(v_base, start + i, start + size - 1 - i, is_less);
                }
            }
        }
        merge_base(v, size / 2, is_less);
        size *= 2;
    }
}

/// Sorts a block of nominal length `size` (a power of two).
///
/// `v` may be shorter than `size`. The missing tail behaves like +infinity:
/// every comparator puts the larger value at the higher index, so those
/// comparators would do nothing and can be skipped.
fn sort_block<T, F: FnMut(&T, &T) -> bool>(v: &mut [T], size: usize, is_less: &mut F) {
    if v.len() < 2 {
        return;
    }
    if let Ok(block) = <&mut [T; BASE]>::try_from(&mut *v) {
        return sort_base(block, is_less);
    }
    let half = size / 2;
    if v.len() <= half {
        return sort_block(v, half, is_less);
    }

    // Depth first: each half is finished before the other is touched.
    sort_block(&mut v[..half], half, is_less);
    sort_block(&mut v[half..], half, is_less);

    // Mirrored stage: compare i with size - 1 - i. This leaves every element
    // of `left` <= every element of `right`, and both halves bitonic.
    // The first `size - v.len()` comparators have their partner in the missing
    // tail and are skipped.
    let v_base = v.as_mut_ptr();
    for i in (size - v.len())..half {
        // SAFETY: `i >= size - v.len()` implies `size - 1 - i < v.len()`, and
        // `i < half < v.len()`.
        unsafe {
            swap_if_less(v_base, i, size - 1 - i, is_less);
        }
    }

    let (left, right) = v.split_at_mut(half);
    merge_block(left, half, is_less);
    merge_block(right, half, is_less);
}

/// Sorts a bitonic block of nominal length `size`.
fn merge_block<T, F: FnMut(&T, &T) -> bool>(v: &mut [T], size: usize, is_less: &mut F) {
    if v.len() < 2 {
        return;
    }
    if let Ok(block) = <&mut [T; BASE]>::try_from(&mut *v) {
        return merge_base(block, BASE, is_less);
    }
    let half = size / 2;
    if v.len() <= half {
        return merge_block(v, half, is_less);
    }

    // Compare i with i + half, skipping partners in the missing tail.
    let v_base = v.as_mut_ptr();
    for i in 0..(v.len() - half) {
        // SAFETY: `i < v.len() - half` implies `i + half < v.len()`.
        unsafe {
            swap_if_less(v_base, i, i + half, is_less);
        }
    }

    // The halves are now independent, so recursion keeps the work local.
    let (left, right) = v.split_at_mut(half);
    merge_block(left, half, is_less);
    merge_block(right, half, is_less);
}

/// Swap two values in the slice pointed to by `v_base` at the position `a_pos` and `b_pos` if the
/// value at position `b_pos` is less than the one at position `a_pos`.
pub unsafe fn swap_if_less<T, F>(v_base: *mut T, a_pos: usize, b_pos: usize, is_less: &mut F)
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
