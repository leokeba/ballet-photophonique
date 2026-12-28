#pragma once

// A stable sort in place. std::stable_sort asks for a scratch buffer of half
// the list, and firmware without exceptions aborts when the heap hasn't one
// that big, though the sort could do without: a recording of 1200 notes
// restarted a controller as it was saved (2026-12-28).

#include <algorithm>
#include <iterator>

namespace photophonique {

namespace detail {

// Merges the sorted [first, mid) and [mid, last) by rotations (SymMerge).
template <typename It, typename Less>
void mergeInPlace(It first, It mid, It last, Less less) {
    if (first == mid || mid == last || !less(*mid, *(mid - 1))) return;
    if (last - first == 2) {
        std::iter_swap(first, mid);
        return;
    }
    It a, b;  // where the halves are cut: what is left of the cuts goes first
    if (mid - first > last - mid) {
        a = first + (mid - first) / 2;
        b = std::lower_bound(mid, last, *a, less);
    } else {
        b = mid + (last - mid) / 2;
        a = std::upper_bound(first, mid, *b, less);
    }
    It cut = std::rotate(a, mid, b);
    mergeInPlace(first, a, cut, less);
    mergeInPlace(cut, b, last, less);
}

}  // namespace detail

template <typename It, typename Less>
void stableSort(It first, It last, Less less) {
    auto n = last - first;
    if (n < 2) return;
    if (n <= 12) {
        for (It i = first + 1; i != last; ++i) std::rotate(std::upper_bound(first, i, *i, less), i, i + 1);
        return;
    }
    It mid = first + n / 2;
    stableSort(first, mid, less);
    stableSort(mid, last, less);
    detail::mergeInPlace(first, mid, last, less);
}

}  // namespace photophonique
