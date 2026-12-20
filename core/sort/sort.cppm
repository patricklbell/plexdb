export module plexdb.sort;

import plexdb.support.sort;

import plexdb.base;

export namespace plexdb::sort {
    template<typename T, typename L>
    void sort(TArrayView<T, L> view) {
        support::sort::pdq_sort(view.ptr, view.ptr + view.length);
    }

    template<typename T, typename L, typename Less>
    void sort(TArrayView<T, L> view, Less less) {
        support::sort::pdq_sort(view.ptr, view.ptr + view.length, less);
    }

    template<typename T, typename L>
    void stable_sort(TArrayView<T, L> view) {
        support::sort::tim_sort(view.ptr, view.ptr + view.length);
    }

    template<typename T, typename L, typename Less>
    void stable_sort(TArrayView<T, L> view, Less less) {
        support::sort::tim_sort(view.ptr, view.ptr + view.length, less);
    }

    template<typename T, typename L>
    void small_sort(TArrayView<T, L> view) {
        support::sort::insertion_sort(view.ptr, view.ptr + view.length);
    }

    template<typename T, typename L, typename Less>
    void small_sort(TArrayView<T, L> view, Less less) {
        support::sort::insertion_sort(view.ptr, view.ptr + view.length, less);
    }
}
