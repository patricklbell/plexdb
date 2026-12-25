export module plexdb.sort;

import plexdb.support.sort;

import plexdb.base;

namespace plexdb::sort {
    // @note std::less<> compares addresses for a type that converts to a pointer and defines only
    // `<=>`, such as AutoString8
    struct ElementLess {
        template<typename T>
        constexpr bool operator()(const T& a, const T& b) const {
            return a < b;
        }
    };
}

export namespace plexdb::sort {
    template<typename T, typename L>
    void sort(TArrayView<T, L> view) {
        support::sort::pdq_sort(view.ptr, view.ptr + view.length, ElementLess{});
    }

    template<typename T, typename L, typename Less>
    void sort(TArrayView<T, L> view, Less less) {
        support::sort::pdq_sort(view.ptr, view.ptr + view.length, less);
    }

    template<typename T, typename L>
    void stable_sort(TArrayView<T, L> view) {
        support::sort::tim_sort(view.ptr, view.ptr + view.length, ElementLess{});
    }

    template<typename T, typename L, typename Less>
    void stable_sort(TArrayView<T, L> view, Less less) {
        support::sort::tim_sort(view.ptr, view.ptr + view.length, less);
    }

    template<typename T, typename L>
    void small_sort(TArrayView<T, L> view) {
        support::sort::insertion_sort(view.ptr, view.ptr + view.length, ElementLess{});
    }

    template<typename T, typename L, typename Less>
    void small_sort(TArrayView<T, L> view, Less less) {
        support::sort::insertion_sort(view.ptr, view.ptr + view.length, less);
    }
}
