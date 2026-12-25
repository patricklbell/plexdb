module;
#include <cpp-sort/sorters/insertion_sorter.h>
#include <cpp-sort/sorters/pdq_sorter.h>
#include <cpp-sort/sorters/tim_sorter.h>

export module plexdb.support.sort;

export namespace plexdb::support::sort {
    template<typename T>
    void pdq_sort(T* start, T* end) {
        ::cppsort::pdq_sort(start, end);
    }
    template<typename T, typename Less>
    void pdq_sort(T* start, T* end, Less less) {
        ::cppsort::pdq_sort(start, end, less);
    }

    template<typename T>
    void tim_sort(T* start, T* end) {
        ::cppsort::tim_sort(start, end);
    }
    template<typename T, typename Less>
    void tim_sort(T* start, T* end, Less less) {
        ::cppsort::tim_sort(start, end, less);
    }

    template<typename T>
    void insertion_sort(T* start, T* end) {
        ::cppsort::insertion_sort(start, end);
    }
    template<typename T, typename Less>
    void insertion_sort(T* start, T* end, Less less) {
        ::cppsort::insertion_sort(start, end, less);
    }
}
