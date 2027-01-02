export module cql.engine.storage.clustering_compare;

import plexdb.base;
import plexdb.os;
import plexdb.btree.policy;
import plexdb.dynamic.containers;
import plexdb.tagged_union;
import plexdb.dynamic.tagged_union;

import cql.language.types;
import cql.language.column_value;
import cql.language.statements;

using namespace plexdb;
using namespace cql::column_types;

export namespace cql::clustering_compare {
    struct ClusteringColumnSpec {
        type::Type type;
        Sort       direction;
    };

    struct ClusteringKeyComparator {
        TArrayView<const ClusteringColumnSpec, U64> columns{nullptr, 0};

        Ordering operator()(TArrayView<const U8, U16> a, TArrayView<const U8, U16> b) const noexcept;
        // The leading columns, up to the first of a type without an order on its bits.
        btree::KeyHead head(TArrayView<const U8, U16> key) const noexcept;
    };
}
