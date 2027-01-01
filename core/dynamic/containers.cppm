// @todo benchmark
module;
#include <initializer_list>
export module plexdb.dynamic.containers;

import plexdb.base;
import plexdb.os.core;

namespace plexdb::detail {
    template<typename T>
    void copy_construct(T* dst, const T* src, U64 count) {
        if constexpr (TriviallyCopyable<T>) {
            if (count > 0) {
                os::memory_copy(static_cast<void*>(dst), src, count * sizeof(T));
            }
        } else {
            for (U64 i = 0; i < count; ++i) {
                new (dst + i) T(src[i]);
            }
        }
    }
}

export namespace plexdb {
    // ========================================================================
    // array
    // ========================================================================
    constexpr U64 DYNAMIC_ARRAY_INITIAL_CAPACITY     = 4;
    constexpr U64 DYNAMIC_ARRAY_CAPACITY_GROWTH_RATE = 2;

    template<typename T, typename Size = U64>
    struct DynamicArray;

    template<typename T, typename Size = U64>
    void clear(struct DynamicArray<T, Size>& arr);

    template<typename T, typename Size>
    void reserve(DynamicArray<T, Size>& arr, Size new_capacity);

    template<typename T, typename Size>
    T& push_back(DynamicArray<T, Size>& arr, const T& value);

    // @todo move construct vs zero initialize
    template<typename T, typename Size>
    struct DynamicArray {
        using Element = T;

        T*   ptr      = nullptr;
        Size length   = 0;
        Size capacity = 0;

        DynamicArray() = default;

        DynamicArray(Size length) {
            reserve(*this, length);
            for (Size i = 0; i < length; ++i) {
                new (ptr + i) T{};
            }
            this->length = length;
        }

        DynamicArray(const DynamicArray& other)
            : ptr(nullptr)
            , length(0)
            , capacity(0) {
            if (other.length > 0) {
                reserve(*this, other.length);
                detail::copy_construct(ptr, other.ptr, other.length);
                length = other.length;
            }
        }

        DynamicArray(DynamicArray&& other) noexcept
            : ptr(other.ptr)
            , length(other.length)
            , capacity(other.capacity) {
            other.ptr      = nullptr;
            other.length   = 0;
            other.capacity = 0;
        }

        DynamicArray& operator=(const DynamicArray& other) {
            if (this != &other) {
                clear(*this);
                reserve(*this, other.length);
                detail::copy_construct(ptr, other.ptr, other.length);
                length = other.length;
            }
            return *this;
        }

        DynamicArray& operator=(DynamicArray&& other) noexcept {
            if (this != &other) {
                clear(*this);
                if (ptr) {
                    os::deallocate(ptr, capacity * sizeof(T));
                }

                ptr      = other.ptr;
                length   = other.length;
                capacity = other.capacity;

                other.ptr      = nullptr;
                other.length   = 0;
                other.capacity = 0;
            }
            return *this;
        }

        ~DynamicArray() {
            clear(*this);
            if (ptr) {
                os::deallocate(ptr, capacity * sizeof(T));
                ptr      = nullptr;
                capacity = 0;
            }
        }

        template<typename L = Size>
        operator TArrayView<const T, L>() const noexcept {
            return {ptr, static_cast<L>(length)};
        }
        template<typename L = Size>
        operator TArrayView<T, L>() noexcept {
            return {ptr, static_cast<L>(length)};
        }

        T* begin() noexcept {
            return ptr;
        }
        T* end() noexcept {
            return ptr + length;
        }

        const T* begin() const noexcept {
            return ptr;
        }
        const T* end() const noexcept {
            return ptr + length;
        }

        const T* cbegin() const noexcept {
            return ptr;
        }
        const T* cend() const noexcept {
            return ptr + length;
        }

        T& operator[](Size index) noexcept {
            assert_true(index >= 0 && index < this->length, "index out of range");
            return ptr[index];
        }

        const T& operator[](Size index) const noexcept {
            assert_true(index >= 0 && index < this->length, "index out of range");
            return ptr[index];
        }

        DynamicArray(std::initializer_list<T> init) {
            reserve(*this, init.size());
            for (const T& v : init) {
                plexdb::push_back(*this, v);
            }
        }

        bool operator==(const DynamicArray& other) const {
            if (length != other.length) {
                return false;
            }
            for (Size i = 0; i < length; ++i) {
                if (!(ptr[i] == other.ptr[i])) {
                    return false;
                }
            }
            return true;
        }
    };

    template<typename T, typename Size>
    void reserve(DynamicArray<T, Size>& arr, Size new_capacity) {
        if (new_capacity <= arr.capacity) {
            return;
        }

        T* new_ptr = reinterpret_cast<T*>(os::allocate(new_capacity * sizeof(T)));

        if constexpr (TriviallyCopyable<T>) {
            detail::copy_construct(new_ptr, arr.ptr, arr.length);
        } else {
            for (Size i = 0; i < arr.length; ++i) {
                new (new_ptr + i) T(move(arr.ptr[i]));
                arr.ptr[i].~T();
            }
        }

        os::deallocate(arr.ptr, arr.capacity * sizeof(T));

        arr.ptr      = new_ptr;
        arr.capacity = new_capacity;
    }

    // @note does not guarantee capacity matches length
    template<typename T, typename Size>
    void resize(DynamicArray<T, Size>& arr, Size new_length) {
        if (new_length > arr.capacity) {
            Size grown_capacity = arr.capacity == 0 ? DYNAMIC_ARRAY_INITIAL_CAPACITY : arr.capacity * DYNAMIC_ARRAY_CAPACITY_GROWTH_RATE;
            reserve(arr, max(grown_capacity, new_length));
        }

        // de/construct elements
        if (new_length >= arr.length) {
            for (Size i = arr.length; i < new_length; ++i) {
                new (arr.ptr + i) T();
            }
        } else {
            for (Size i = new_length; i < arr.length; ++i) {
                arr.ptr[i].~T();
            }
        }

        arr.length = new_length;
    }

}

namespace plexdb::detail {
    template<typename T, typename Size>
    void reserve_for_push(DynamicArray<T, Size>& arr) {
        if (arr.length == arr.capacity) {
            Size new_capacity = arr.capacity == 0 ? DYNAMIC_ARRAY_INITIAL_CAPACITY : arr.capacity * DYNAMIC_ARRAY_CAPACITY_GROWTH_RATE;
            reserve(arr, new_capacity);
        }
    }
}

export namespace plexdb {
    template<typename T, typename Size>
    T& push_back(DynamicArray<T, Size>& arr, const T& value) {
        detail::reserve_for_push(arr);
        T* location = arr.ptr + arr.length;

        new (location) T(value);
        ++arr.length;

        return *location;
    }

    template<typename T, typename Size>
    T& push_back(DynamicArray<T, Size>& arr, T&& value) {
        detail::reserve_for_push(arr);
        T* location = arr.ptr + arr.length;

        new (location) T(move(value));
        ++arr.length;

        return *location;
    }

    template<typename T, typename Size, typename... Args>
    T& emplace_back(DynamicArray<T, Size>& arr, Args&&... args) {
        detail::reserve_for_push(arr);
        T* location = arr.ptr + arr.length;

        new (location) T(forward<Args>(args)...);
        ++arr.length;

        return *location;
    }

    template<typename T, typename Size>
    void pop_back(DynamicArray<T, Size>& arr) {
        if (arr.length == 0) {
            return;
        }

        --arr.length;
        arr.ptr[arr.length].~T();
    }

    template<typename T, typename Size>
    void clear(DynamicArray<T, Size>& arr) {
        if constexpr (!TriviallyCopyable<T>) {
            for (Size i = 0; i < arr.length; ++i) {
                arr.ptr[i].~T();
            }
        }

        arr.length = 0;
    }

    template<typename T, typename Size, typename V>
    bool contains(const DynamicArray<T, Size>& arr, const V& value) {
        for (const T& element : arr) {
            if (element == value) {
                return true;
            }
        }
        return false;
    }

    // removes every element equal to `value`, keeping the order of the rest
    template<typename T, typename Size, typename V>
    void remove_value(DynamicArray<T, Size>& arr, const V& value) {
        Size kept = 0;
        for (Size i = 0; i < arr.length; ++i) {
            if (!(arr.ptr[i] == value)) {
                if (kept != i) {
                    arr.ptr[kept] = move(arr.ptr[i]);
                }
                ++kept;
            }
        }
        while (arr.length > kept) {
            pop_back(arr);
        }
    }

    // @warn @perf requires shifting all subsequent entries by copy constructing each time, generally use a linked list instead
    template<typename T, typename Size, typename... Args>
        requires TriviallyCopyable<T>
    T* insert(DynamicArray<T, Size>& arr, U64 idx, Args&&... args) {
        // @todo avoid unnecessary double move construct
        detail::reserve_for_push(arr);

        ++arr.length;
        for (Size i = arr.length - 1; i > idx; --i) {
            new (arr.ptr + i) T(move(arr.ptr[i - 1]));
            arr.ptr[i - 1].~T();
        }

        new (arr.ptr + idx) T(forward<Args>(args)...);

        return arr.ptr + idx;
    }

    template<typename T, typename Size>
        requires requires(const T& part) { String8(part); }
    AutoString8 join(const DynamicArray<T, Size>& parts, String8 separator) {
        AutoString8 out;
        for (Size i = 0; i < parts.length; i++) {
            if (i > 0) {
                out += separator;
            }
            out += String8(parts[i]);
        }
        return out;
    }

    // ========================================================================
    // tagged map
    //   Contiguous entries behind a tagged index. Removing moves the last entry into the gap.
    //   @note insert and remove invalidate iterators and pointers; MapFixedChained does not
    // ========================================================================
    template<typename K, typename V>
    struct DynamicTaggedMap;

    template<typename K, typename V, typename KArgs, typename VArgs>
    V* insert(DynamicTaggedMap<K, V>& map, KArgs&& key, VArgs&& value);

    template<typename K, typename V>
    struct DynamicTaggedMap {
        using Key   = K;
        using Value = V;

        DynamicArray<Pair<K, V>> entries;
        DynamicArray<TaggedCell> cells;

        DynamicTaggedMap() = default;

        DynamicTaggedMap(std::initializer_list<Pair<K, V>> init) {
            for (const Pair<K, V>& p : init) {
                insert(*this, p.first, p.second);
            }
        }

        Pair<K, V>* begin() noexcept {
            return entries.begin();
        }
        Pair<K, V>* end() noexcept {
            return entries.end();
        }
        const Pair<K, V>* begin() const noexcept {
            return entries.begin();
        }
        const Pair<K, V>* end() const noexcept {
            return entries.end();
        }
    };

    // ========================================================================
    // tagged set
    //   Same order and invalidation as DynamicTaggedMap.
    // ========================================================================
    template<typename K>
    struct DynamicTaggedSet;

    template<typename K>
    const K* insert(DynamicTaggedSet<K>& set, const K& key);

    template<typename K>
    struct DynamicTaggedSet {
        using Key = K;

        DynamicArray<K>          entries;
        DynamicArray<TaggedCell> cells;

        DynamicTaggedSet() = default;

        DynamicTaggedSet(std::initializer_list<K> init) {
            for (const K& k : init) {
                insert(*this, k);
            }
        }

        K* begin() noexcept {
            return entries.begin();
        }
        K* end() noexcept {
            return entries.end();
        }
        const K* begin() const noexcept {
            return entries.begin();
        }
        const K* end() const noexcept {
            return entries.end();
        }
    };
}

namespace plexdb::detail {
    DynamicArray<TaggedCell> cells_for(U64 entry_count);
    bool                     is_oversized(U64 cell_count, U64 entry_count);

    template<typename K, typename V>
    const K& key_of(const DynamicTaggedMap<K, V>& map, U64 position) {
        return map.entries.ptr[position].first;
    }
    template<typename K>
    const K& key_of(const DynamicTaggedSet<K>& set, U64 position) {
        return set.entries.ptr[position];
    }

    template<typename Table>
    TaggedIndex index_of(const Table& table) {
        return TaggedIndex{.cells = table.cells.ptr, .cell_count = table.cells.length};
    }

    template<typename Table>
    TaggedCell* find_cell(const Table& table, const typename Table::Key& key) {
        return find(index_of(table), hash(key), [&](U64 position) { return key_of(table, position) == key; });
    }

    template<typename Table>
    void reserve_cells(Table& table, U64 count) {
        if (count <= capacity(index_of(table))) {
            return;
        }
        table.cells       = cells_for(count);
        TaggedIndex index = index_of(table);
        for (U64 i = 0; i < table.entries.length; i++) {
            insert(index, hash(key_of(table, i)), i);
        }
    }

    template<typename Table, typename... Args>
    auto& add_entry(Table& table, Args&&... args) {
        U64 position = table.entries.length;
        reserve_cells(table, position + 1);
        emplace_back(table.entries, forward<Args>(args)...);
        TaggedIndex index = index_of(table);
        insert(index, hash(key_of(table, position)), position);
        return table.entries[position];
    }

    template<typename Table>
    bool try_remove_entry(Table& table, const typename Table::Key& key) {
        TaggedCell* cell = find_cell(table, key);
        if (cell == nullptr) {
            return false;
        }
        TaggedIndex index    = index_of(table);
        U64         position = cell->position;
        U64         last     = table.entries.length - 1;
        remove(index, cell);
        if (position != last) {
            TaggedCell* moved       = find(index, hash(key_of(table, last)), [&](U64 other) { return other == last; });
            moved->position         = U32(position);
            table.entries[position] = move(table.entries[last]);
        }
        pop_back(table.entries);
        return true;
    }

    template<typename Table>
    void clear_entries(Table& table) {
        if (is_oversized(table.cells.length, table.entries.length)) {
            table = {};
        } else if (table.entries.length > 0) {
            TaggedIndex index = index_of(table);
            clear(index);
            clear(table.entries);
        }
    }
}

export namespace plexdb {
    template<typename K, typename V>
    U64 length(const DynamicTaggedMap<K, V>& map) {
        return map.entries.length;
    }

    template<typename K, typename V>
    V* find(DynamicTaggedMap<K, V>& map, const K& key) {
        TaggedCell* cell = detail::find_cell(map, key);
        return cell == nullptr ? nullptr : &map.entries[cell->position].second;
    }

    template<typename K, typename V>
    const V* find(const DynamicTaggedMap<K, V>& map, const K& key) {
        TaggedCell* cell = detail::find_cell(map, key);
        return cell == nullptr ? nullptr : &map.entries[cell->position].second;
    }

    template<typename K, typename V, typename KArgs, typename VArgs>
    V* insert(DynamicTaggedMap<K, V>& map, KArgs&& key, VArgs&& value) {
        V* found = find(map, key);
        if (found == nullptr) {
            return &detail::add_entry(map, forward<KArgs>(key), forward<VArgs>(value)).second;
        }
        *found = forward<VArgs>(value);
        return found;
    }

    template<typename K, typename V, typename KArgs, typename VArgs>
    V* try_insert(DynamicTaggedMap<K, V>& map, KArgs&& key, VArgs&& value) {
        return find(map, key) != nullptr ? nullptr : &detail::add_entry(map, forward<KArgs>(key), forward<VArgs>(value)).second;
    }

    // default constructs a missing value
    template<typename K, typename V>
    V* find_or_insert(DynamicTaggedMap<K, V>& map, const K& key) {
        V* found = find(map, key);
        return found != nullptr ? found : insert(map, key, V{});
    }

    template<typename K, typename V>
    bool try_remove(DynamicTaggedMap<K, V>& map, const K& key) {
        return detail::try_remove_entry(map, key);
    }

    template<typename K, typename V>
    void remove(DynamicTaggedMap<K, V>& map, const K& key) {
        [[maybe_unused]] bool removed = try_remove(map, key);
        assert_true(removed, "attempting to remove key which is not present");
    }

    template<typename K, typename V>
    void clear(DynamicTaggedMap<K, V>& map) {
        detail::clear_entries(map);
    }

    template<typename K, typename V>
    void reserve(DynamicTaggedMap<K, V>& map, U64 count) {
        reserve(map.entries, count);
        detail::reserve_cells(map, count);
    }

    template<typename K>
    U64 length(const DynamicTaggedSet<K>& set) {
        return set.entries.length;
    }

    template<typename K>
    bool contains(const DynamicTaggedSet<K>& set, const K& key) {
        return detail::find_cell(set, key) != nullptr;
    }

    template<typename K>
    const K* insert(DynamicTaggedSet<K>& set, const K& key) {
        TaggedCell* cell = detail::find_cell(set, key);
        return cell != nullptr ? &set.entries[cell->position] : &detail::add_entry(set, key);
    }

    template<typename K>
    const K* try_insert(DynamicTaggedSet<K>& set, const K& key) {
        return contains(set, key) ? nullptr : &detail::add_entry(set, key);
    }

    template<typename K>
    bool try_remove(DynamicTaggedSet<K>& set, const K& key) {
        return detail::try_remove_entry(set, key);
    }

    template<typename K>
    void remove(DynamicTaggedSet<K>& set, const K& key) {
        [[maybe_unused]] bool removed = try_remove(set, key);
        assert_true(removed, "attempting to remove key which is not present");
    }

    template<typename K>
    void clear(DynamicTaggedSet<K>& set) {
        detail::clear_entries(set);
    }

    // ========================================================================
    // unique_ptr
    // ========================================================================
    template<typename T>
    struct UniquePtr {
        T*  ptr        = nullptr;
        U64 byte_count = 0;

        UniquePtr() = default;
        explicit UniquePtr(T* ptr, U64 byte_count)
            : ptr(ptr)
            , byte_count(byte_count) {
        }
        UniquePtr(UniquePtr&& other) noexcept
            : ptr(exchange(other.ptr, nullptr))
            , byte_count(exchange(other.byte_count, 0)) {
        }
        UniquePtr& operator=(UniquePtr&& other) noexcept {
            if (this != &other) {
                if (ptr) {
                    ptr->~T();
                    os::deallocate(ptr, byte_count);
                }
                ptr        = exchange(other.ptr, nullptr);
                byte_count = exchange(other.byte_count, 0);
            }
            return *this;
        }
        UniquePtr(const UniquePtr&)            = delete;
        UniquePtr& operator=(const UniquePtr&) = delete;
        ~UniquePtr() {
            if (ptr) {
                ptr->~T();
                os::deallocate(ptr, byte_count);
            }
        }

        T& operator*() const noexcept {
            return *ptr;
        }
        T* operator->() const noexcept {
            return ptr;
        }
        explicit operator bool() const noexcept {
            return ptr != nullptr;
        }
    };

    // ========================================================================
    // deque
    // ========================================================================
    template<typename T>
    struct DynamicDeque;

    template<typename T>
    void clear(DynamicDeque<T>& deque);

    template<typename T>
    struct DynamicDeque {
        using Node = typename Deque<T>::Node;

        Deque<T> deque;

        DynamicDeque() = default;

        DynamicDeque(const DynamicDeque& other) {
            for (const T& value : other) {
                emplace_back(*this, value);
            }
        }

        DynamicDeque(DynamicDeque&& other) noexcept
            : deque(other.deque) {
            other.deque = {};
        }

        DynamicDeque& operator=(const DynamicDeque& other) {
            if (this != &other) {
                clear(*this);

                for (const T& value : other) {
                    emplace_back(*this, value);
                }
            }

            return *this;
        }

        DynamicDeque& operator=(DynamicDeque&& other) noexcept {
            if (this != &other) {
                clear(*this);

                deque       = other.deque;
                other.deque = {};
            }

            return *this;
        }

        ~DynamicDeque() {
            clear(*this);
        }

        auto begin() noexcept {
            return deque.begin();
        }

        auto end() noexcept {
            return deque.end();
        }

        auto begin() const noexcept {
            return deque.begin();
        }

        auto end() const noexcept {
            return deque.end();
        }
    };

    template<typename T>
    T* front(DynamicDeque<T>& deque) {
        return front(deque.deque);
    }

    template<typename T>
    const T* front(const DynamicDeque<T>& deque) {
        return front(deque.deque);
    }

    template<typename T>
    T* back(DynamicDeque<T>& deque) {
        return back(deque.deque);
    }

    template<typename T>
    const T* back(const DynamicDeque<T>& deque) {
        return back(deque.deque);
    }

    template<typename T, typename... Args>
    typename DynamicDeque<T>::Node* emplace_back(DynamicDeque<T>& deque, Args&&... args) {
        using Node = typename DynamicDeque<T>::Node;

        Node* node = reinterpret_cast<Node*>(os::allocate(sizeof(Node)));
        new (node) Node{
            .value = T(forward<Args>(args)...),
        };

        push_back(deque.deque, node);

        return node;
    }

    template<typename T, typename... Args>
    typename DynamicDeque<T>::Node* emplace_front(DynamicDeque<T>& deque, Args&&... args) {
        using Node = typename DynamicDeque<T>::Node;

        Node* node = reinterpret_cast<Node*>(os::allocate(sizeof(Node)));
        new (node) Node{
            .value = T(forward<Args>(args)...),
        };

        push_front(deque.deque, node);

        return node;
    }

    template<typename T>
    typename DynamicDeque<T>::Node* push_back(DynamicDeque<T>& deque, const T& value) {
        return emplace_back(deque, value);
    }

    template<typename T>
    typename DynamicDeque<T>::Node* push_back(DynamicDeque<T>& deque, T&& value) {
        return emplace_back(deque, move(value));
    }

    template<typename T>
    typename DynamicDeque<T>::Node* push_front(DynamicDeque<T>& deque, const T& value) {
        return emplace_front(deque, value);
    }

    template<typename T>
    typename DynamicDeque<T>::Node* push_front(DynamicDeque<T>& deque, T&& value) {
        return emplace_front(deque, move(value));
    }

    template<typename T>
    void pop_front(DynamicDeque<T>& deque) {
        auto* node = deque.deque.head;

        pop_front(deque.deque);

        node->~Node();
        os::deallocate(node, sizeof(*node));
    }

    template<typename T>
    void pop_back(DynamicDeque<T>& deque) {
        auto* node = deque.deque.tail;

        pop_back(deque.deque);

        node->~Node();
        os::deallocate(node, sizeof(*node));
    }

    template<typename T>
    void remove(DynamicDeque<T>& deque, typename DynamicDeque<T>::Node* node) {
        remove(deque.deque, node);

        node->~Node();
        os::deallocate(node, sizeof(*node));
    }

    template<typename T>
    void clear(DynamicDeque<T>& deque) {
        auto* node = deque.deque.head;

        while (node != nullptr) {
            auto* next = node->next;

            node->~Node();
            os::deallocate(node, sizeof(*node));

            node = next;
        }

        clear(deque.deque);
    }

    // ========================================================================
    // types
    // ========================================================================
    template<typename T>
    struct IsDynamicArrayHelper {
        static constexpr bool value = false;
    };
    template<typename T>
    struct IsDynamicArrayHelper<DynamicArray<T>> {
        static constexpr bool value = true;
    };
    template<typename T>
    struct IsDynamicSetHelper {
        static constexpr bool value = false;
    };
    template<typename T>
    struct IsDynamicSetHelper<DynamicTaggedSet<T>> {
        static constexpr bool value = true;
    };
    template<typename T>
    struct IsDynamicMapHelper {
        static constexpr bool value = false;
    };
    template<typename U, typename V>
    struct IsDynamicMapHelper<DynamicTaggedMap<U, V>> {
        static constexpr bool value = true;
    };

    template<typename T>
    concept IsDynamicArray = IsDynamicArrayHelper<T>::value;
    template<typename T>
    concept IsDynamicSet = IsDynamicSetHelper<T>::value;
    template<typename T>
    concept IsDynamicMap = IsDynamicMapHelper<T>::value;

    // array
    template<typename List, typename = void>
    struct ExpandDynamicArrayHelper;

    template<typename... Ts>
    struct ExpandDynamicArrayHelper<TypeList<Ts...>> {
        using type = TypeList<DynamicArray<Ts>...>;
    };

    template<typename Ts>
    using ExpandDynamicArray = ExpandDynamicArrayHelper<Ts>::type;

    // map
    template<typename K, typename ValueList>
    struct ExpandDynamicMapValuesHelper;

    template<typename K, typename... Vs>
    struct ExpandDynamicMapValuesHelper<K, TypeList<Vs...>> {
        using type = TypeList<DynamicTaggedMap<K, Vs>...>;
    };

    template<typename Ks, typename Vs>
    struct ExpandDynamicMapHelper;

    template<typename K1, typename... Ks, typename Vs>
    struct ExpandDynamicMapHelper<TypeList<K1, Ks...>, Vs> {
    private:
        using K1Maps  = typename ExpandDynamicMapValuesHelper<K1, Vs>::type;
        using K2NMaps = typename ExpandDynamicMapHelper<TypeList<Ks...>, Vs>::type;

    public:
        using type = Concat<K1Maps, K2NMaps>;
    };

    template<typename Vs>
    struct ExpandDynamicMapHelper<TypeList<>, Vs> {
        using type = TypeList<>;
    };

    template<typename Ks, typename Vs>
    using ExpandDynamicMap = ExpandDynamicMapHelper<Ks, Vs>::type;

    // set
    template<typename List, typename = void>
    struct ExpandDynamicSetHelper;

    template<typename... Ts>
    struct ExpandDynamicSetHelper<TypeList<Ts...>> {
        using type = TypeList<DynamicTaggedSet<Ts>...>;
    };

    template<typename Ts>
    using ExpandDynamicSet = ExpandDynamicSetHelper<Ts>::type;
}
