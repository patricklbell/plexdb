// @todo benchmark
module;
#include <initializer_list>
export module plexdb.dynamic.containers;

import plexdb.base;
import plexdb.os.core;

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
                for (Size i = 0; i < other.length; ++i) {
                    new (ptr + i) T(other.ptr[i]);
                }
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
                for (Size i = 0; i < other.length; ++i) {
                    new (ptr + i) T(other.ptr[i]);
                }
                length = other.length;
            }
            return *this;
        }

        DynamicArray& operator=(DynamicArray&& other) noexcept {
            if (this != &other) {
                clear(*this);
                if (ptr) {
                    os::deallocate(ptr);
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
                os::deallocate(ptr);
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

        Size bytes   = new_capacity * sizeof(T);
        T*   new_ptr = reinterpret_cast<T*>(os::allocate(bytes));

        // move-construct into new memory
        for (Size i = 0; i < arr.length; ++i) {
            new (new_ptr + i) T(move(arr.ptr[i]));
            arr.ptr[i].~T();
        }

        os::deallocate(arr.ptr);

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

    template<typename T, typename Size>
    void reserve_for_push(DynamicArray<T, Size>& arr) {
        if (arr.length == arr.capacity) {
            Size new_capacity = arr.capacity == 0 ? DYNAMIC_ARRAY_INITIAL_CAPACITY : arr.capacity * DYNAMIC_ARRAY_CAPACITY_GROWTH_RATE;
            reserve(arr, new_capacity);
        }
    }

    template<typename T, typename Size>
    T& push_back(DynamicArray<T, Size>& arr, const T& value) {
        reserve_for_push(arr);
        T* location = arr.ptr + arr.length;

        new (location) T(value);
        ++arr.length;

        return *location;
    }

    template<typename T, typename Size>
    T& push_back(DynamicArray<T, Size>& arr, T&& value) {
        reserve_for_push(arr);
        T* location = arr.ptr + arr.length;

        new (location) T(move(value));
        ++arr.length;

        return *location;
    }

    template<typename T, typename Size, typename... Args>
    T& emplace_back(DynamicArray<T, Size>& arr, Args&&... args) {
        reserve_for_push(arr);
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
        for (Size i = 0; i < arr.length; ++i) {
            arr.ptr[i].~T();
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
    T& insert(DynamicArray<T, Size>& arr, U64 idx, Args&&... args) {
        // @todo avoid unnecessary double move construct
        reserve_for_push(arr);

        ++arr.length;
        for (Size i = arr.length - 1; i > idx; --i) {
            new (arr.ptr + i) T(move(arr.ptr[i - 1]));
            arr.ptr[i - 1].~T();
        }

        new (arr.ptr + idx) T(forward<Args>(args)...);

        return *(arr.ptr + idx);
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
    // hash index
    //   Open addressed table from hashes to positions in a dense array its owner keeps. Holds part
    //   of each hash, so it grows and erases without looking at the entries.
    // ========================================================================
    constexpr U64 HASH_INDEX_INITIAL_CELLS = 16;

    struct HashCell {
        U32 tag      = 0;
        U32 position = 0; // 1 + position in the entries, 0 when empty
    };

    struct HashIndex {
        DynamicArray<HashCell> cells; // a power of two, at most 3/4 used
    };

    // @note the top bits pick the cell, so hashes that differ only in their low bits spread out
    inline U32 hash_tag(U64 hash) {
        return U32((hash * 0x9E3779B97F4A7C15_u64) >> 32);
    }

    inline U64 home_cell(const HashIndex& index, U32 tag) {
        return (U64(tag) * index.cells.length) >> 32;
    }

    // the cell of the entry with this tag for which `matches(position)` holds, or MAX_U64
    template<typename Matches>
    U64 find_cell(const HashIndex& index, U32 tag, Matches matches) {
        if (index.cells.length == 0) {
            return MAX_U64;
        }
        U64 mask = index.cells.length - 1;
        for (U64 i = home_cell(index, tag);; i = (i + 1) & mask) {
            HashCell cell = index.cells.ptr[i];
            if (cell.position == 0) {
                return MAX_U64;
            }
            if (cell.tag == tag && matches(U64(cell.position - 1))) {
                return i;
            }
        }
    }

    inline void place_cell(HashIndex& index, HashCell cell) {
        U64 mask = index.cells.length - 1;
        U64 i    = home_cell(index, cell.tag);
        while (index.cells.ptr[i].position != 0) {
            i = (i + 1) & mask;
        }
        index.cells.ptr[i] = cell;
    }

    // makes room for `count` entries in total
    inline void reserve(HashIndex& index, U64 count) {
        U64 cell_count = max(index.cells.length, HASH_INDEX_INITIAL_CELLS);
        while (count * 4 > cell_count * 3) {
            cell_count *= 2;
        }
        if (cell_count == index.cells.length) {
            return;
        }
        DynamicArray<HashCell> old = move(index.cells);
        index.cells                = DynamicArray<HashCell>(cell_count);
        for (HashCell cell : old) {
            if (cell.position != 0) {
                place_cell(index, cell);
            }
        }
    }

    // adds the entry at `position`, the last one
    inline void insert_cell(HashIndex& index, U32 tag, U64 position) {
        assert_true(position < MAX_U32, "too many entries for a hash index");
        reserve(index, position + 1);
        place_cell(index, HashCell{.tag = tag, .position = U32(position + 1)});
    }

    // moves later cells back over the hole, so a probe never has to skip one
    inline void erase_cell(HashIndex& index, U64 hole) {
        U64 mask = index.cells.length - 1;
        for (U64 i = (hole + 1) & mask; index.cells.ptr[i].position != 0; i = (i + 1) & mask) {
            U64 distance = (i - home_cell(index, index.cells.ptr[i].tag)) & mask;
            if (distance >= ((i - hole) & mask)) {
                index.cells.ptr[hole] = index.cells.ptr[i];
                hole                  = i;
            }
        }
        index.cells.ptr[hole] = HashCell{};
    }

    // erases the cell at `cell_idx` and points the last entry's cell at the position it frees,
    // which the owner must fill with that entry
    inline U64 erase_and_relocate_last(HashIndex& index, U64 cell_idx, U32 last_tag, U64 last) {
        U64 position = index.cells.ptr[cell_idx].position - 1;
        erase_cell(index, cell_idx);
        if (position != last) {
            U64 last_cell = find_cell(index, last_tag, [last](U64 p) { return p == last; });

            index.cells.ptr[last_cell].position = U32(position + 1);
        }
        return position;
    }

    // forgets every entry; `count` is how many there were
    // @note clearing costs as much as the table is large, so one far too large for its last use is
    // released rather than cleared each time from then on
    inline bool clear(HashIndex& index, U64 count) {
        bool oversized = index.cells.length > 4 * HASH_INDEX_INITIAL_CELLS && count * 16 < index.cells.length;
        if (oversized) {
            index.cells = DynamicArray<HashCell>();
        } else if (count > 0) {
            os::memory_zero(index.cells.ptr, index.cells.length * sizeof(HashCell));
        }
        return oversized;
    }

    // ========================================================================
    // map
    //   Entries are contiguous and in insertion order until one is removed, which moves the last
    //   entry into its place.
    //   @note inserting or removing invalidates iterators and pointers to values
    // ========================================================================
    template<typename K, typename V>
    struct DynamicMap;

    template<typename K, typename V, typename KArgs, typename VArgs>
    V& insert(DynamicMap<K, V>& map, KArgs&& key, VArgs&& value);

    template<typename K, typename V>
    struct DynamicMap {
        using Key   = K;
        using Value = V;

        DynamicArray<Pair<K, V>> entries;
        HashIndex                index;

        DynamicMap() = default;

        DynamicMap(std::initializer_list<Pair<K, V>> init) {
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

    template<typename K, typename V>
    U64 find_cell(const DynamicMap<K, V>& map, const K& key) {
        return find_cell(map.index, hash_tag(hash(key)), [&map, &key](U64 i) { return map.entries.ptr[i].first == key; });
    }

    template<typename K, typename V>
    U64 length(const DynamicMap<K, V>& map) {
        return map.entries.length;
    }

    template<typename K, typename V>
    V* find(DynamicMap<K, V>& map, const K& key) {
        U64 cell = find_cell(map, key);
        return cell == MAX_U64 ? nullptr : &map.entries[map.index.cells[cell].position - 1].second;
    }

    template<typename K, typename V>
    const V* find(const DynamicMap<K, V>& map, const K& key) {
        U64 cell = find_cell(map, key);
        return cell == MAX_U64 ? nullptr : &map.entries[map.index.cells[cell].position - 1].second;
    }

    // the value of `key`, default constructed if there was none
    template<typename K, typename V>
    V& find_or_insert(DynamicMap<K, V>& map, const K& key) {
        V* found = find(map, key);
        return found != nullptr ? *found : insert(map, key, V{});
    }

    template<typename K, typename V>
    bool remove(DynamicMap<K, V>& map, const K& key) {
        U64 cell = find_cell(map, key);
        if (cell == MAX_U64) {
            return false;
        }
        U64 last     = map.entries.length - 1;
        U64 position = erase_and_relocate_last(map.index, cell, hash_tag(hash(map.entries[last].first)), last);
        if (position != last) {
            map.entries[position] = move(map.entries[last]);
        }
        pop_back(map.entries);
        return true;
    }

    template<typename K, typename V, typename KArgs, typename VArgs>
    V& insert(DynamicMap<K, V>& map, KArgs&& key, VArgs&& value) {
        if (V* found = find(map, key)) {
            *found = forward<VArgs>(value);
            return *found;
        }
        U32 tag = hash_tag(hash(key));
        emplace_back(map.entries, forward<KArgs>(key), forward<VArgs>(value));
        U64 position = map.entries.length - 1;
        insert_cell(map.index, tag, position);
        return map.entries[position].second;
    }

    template<typename K, typename V>
    void clear(DynamicMap<K, V>& map) {
        if (clear(map.index, map.entries.length)) {
            map.entries = DynamicArray<Pair<K, V>>();
        } else {
            clear(map.entries);
        }
    }

    template<typename K, typename V>
    void reserve(DynamicMap<K, V>& map, U64 count) {
        reserve(map.entries, count);
        reserve(map.index, count);
    }

    // ========================================================================
    // set
    //   Ordered and invalidated as DynamicMap is.
    // ========================================================================
    template<typename K>
    struct DynamicSet;

    template<typename K>
    bool insert(DynamicSet<K>& set, const K& key);

    template<typename K>
    struct DynamicSet {
        using Key = K;

        DynamicArray<K> entries;
        HashIndex       index;

        DynamicSet() = default;

        DynamicSet(std::initializer_list<K> init) {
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

    template<typename K>
    U64 find_cell(const DynamicSet<K>& set, const K& key) {
        return find_cell(set.index, hash_tag(hash(key)), [&set, &key](U64 i) { return set.entries.ptr[i] == key; });
    }

    template<typename K>
    U64 length(const DynamicSet<K>& set) {
        return set.entries.length;
    }

    template<typename K>
    bool contains(const DynamicSet<K>& set, const K& key) {
        return find_cell(set, key) != MAX_U64;
    }

    template<typename K>
    bool remove(DynamicSet<K>& set, const K& key) {
        U64 cell = find_cell(set, key);
        if (cell == MAX_U64) {
            return false;
        }
        U64 last     = set.entries.length - 1;
        U64 position = erase_and_relocate_last(set.index, cell, hash_tag(hash(set.entries[last])), last);
        if (position != last) {
            set.entries[position] = move(set.entries[last]);
        }
        pop_back(set.entries);
        return true;
    }

    template<typename K>
    bool insert(DynamicSet<K>& set, const K& key) {
        if (contains(set, key)) {
            return false;
        }
        U32 tag = hash_tag(hash(key));
        push_back(set.entries, key);
        insert_cell(set.index, tag, set.entries.length - 1);
        return true;
    }

    template<typename K>
    void clear(DynamicSet<K>& set) {
        if (clear(set.index, set.entries.length)) {
            set.entries = DynamicArray<K>();
        } else {
            clear(set.entries);
        }
    }

    // ========================================================================
    // unique_ptr
    // ========================================================================
    template<typename T>
    struct UniquePtr {
        T* ptr = nullptr;

        UniquePtr() = default;
        explicit UniquePtr(T* p)
            : ptr(p) {
        }
        UniquePtr(UniquePtr&& other) noexcept
            : ptr(other.ptr) {
            other.ptr = nullptr;
        }
        UniquePtr& operator=(UniquePtr&& other) noexcept {
            if (this != &other) {
                if (ptr) {
                    ptr->~T();
                    os::deallocate(ptr);
                }
                ptr       = other.ptr;
                other.ptr = nullptr;
            }
            return *this;
        }
        UniquePtr(const UniquePtr&)            = delete;
        UniquePtr& operator=(const UniquePtr&) = delete;
        ~UniquePtr() {
            if (ptr) {
                ptr->~T();
                os::deallocate(ptr);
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
        os::deallocate(node);
    }

    template<typename T>
    void pop_back(DynamicDeque<T>& deque) {
        auto* node = deque.deque.tail;

        pop_back(deque.deque);

        node->~Node();
        os::deallocate(node);
    }

    template<typename T>
    void remove(DynamicDeque<T>& deque, typename DynamicDeque<T>::Node* node) {
        remove(deque.deque, node);

        node->~Node();
        os::deallocate(node);
    }

    template<typename T>
    void clear(DynamicDeque<T>& deque) {
        auto* node = deque.deque.head;

        while (node != nullptr) {
            auto* next = node->next;

            node->~Node();
            os::deallocate(node);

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
    struct IsDynamicSetHelper<DynamicSet<T>> {
        static constexpr bool value = true;
    };
    template<typename T>
    struct IsDynamicMapHelper {
        static constexpr bool value = false;
    };
    template<typename U, typename V>
    struct IsDynamicMapHelper<DynamicMap<U, V>> {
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
        using type = TypeList<DynamicMap<K, Vs>...>;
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
        using type = TypeList<DynamicSet<Ts>...>;
    };

    template<typename Ts>
    using ExpandDynamicSet = ExpandDynamicSetHelper<Ts>::type;
}
