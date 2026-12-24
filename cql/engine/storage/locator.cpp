module cql.engine.storage.locator;

namespace cql::engine {
    KeyBounds exactly(DynamicArray<U8> key) {
        KeyBounds bounds{.begin = key, .end = {}, .has_begin = true, .has_end = true, .is_equality = true};
        bounds.end = move(key);
        return bounds;
    }

    bool is_bounded(const KeyBounds& bounds) {
        return bounds.has_begin || bounds.has_end;
    }

    bool within(const KeyBounds& bounds, TArrayView<const U8, U16> key, const clustering_compare::ClusteringKeyComparator& compare) {
        if (bounds.has_begin) {
            Ordering o = compare(key, bounds.begin);
            if (o == Ordering::Less || (o == Ordering::Equal && !bounds.begin_inclusive)) {
                return false;
            }
        }
        if (bounds.has_end) {
            Ordering o = compare(key, bounds.end);
            if (o == Ordering::Greater || (o == Ordering::Equal && !bounds.end_inclusive)) {
                return false;
            }
        }
        return true;
    }
}
