export module plexdb.dynamic.shared_list;

import plexdb.base;
import plexdb.dynamic.containers;
import plexdb.dynamic.shared;

export namespace plexdb {
    // A persistent singly linked list. Each node is one Shared allocation holding an element, its
    // reference count and the rest of the list, so a list made from another shares its unchanged tail.
    // @note an element is shared by every list it is linked into: change a list only through these functions
    template<typename T>
    struct SharedList {
        struct Node {
            T            value;
            Shared<Node> next;
        };

        struct Iterator {
            Node* node = nullptr;

            T& operator*() const {
                return node->value;
            }
            T* operator->() const {
                return &node->value;
            }
            Iterator& operator++() {
                node = node->next ? &*node->next : nullptr;
                return *this;
            }
            bool operator==(const Iterator&) const = default;
        };

        Shared<Node> head;

        SharedList()                  = default;
        SharedList(const SharedList&) = default;
        SharedList(SharedList&&)      = default;

        SharedList& operator=(SharedList o) noexcept {
            Shared<Node> previous = move(head);
            head                  = move(o.head);
            o.head                = move(previous);
            return *this;
        }

        // Releases the nodes only this list holds one at a time rather than recursively.
        ~SharedList() {
            while (head && head.box->references == 1) {
                Shared<Node> next = move(head->next);
                head              = move(next);
            }
        }

        Iterator begin() const {
            return Iterator{head ? &*head : nullptr};
        }
        Iterator end() const {
            return Iterator{};
        }
    };

    template<typename T>
    void push_front(SharedList<T>& list, T value) {
        list.head = make_shared<typename SharedList<T>::Node>(move(value), move(list.head));
    }

    // Unlinks the first element that `matches`, if any. The elements before it are replaced by
    // `copy` of them, since other lists may share their nodes; the elements after it stay shared.
    template<typename T, typename Matches, typename Copy>
    bool remove_first(SharedList<T>& list, Matches matches, Copy copy) {
        using Node = typename SharedList<T>::Node;
        DynamicArray<const Node*> before;
        const Node*               found = list.head ? &*list.head : nullptr;
        while (found != nullptr && !matches(found->value)) {
            push_back(before, found);
            found = found->next ? &*found->next : nullptr;
        }
        if (found == nullptr) {
            return false;
        }
        Shared<Node> rest = found->next;
        for (U64 i = before.length; i-- > 0;) {
            rest = make_shared<Node>(copy(before[i]->value), move(rest));
        }
        SharedList<T> previous;
        previous.head = move(list.head);
        list.head     = move(rest);
        return true;
    }
}
