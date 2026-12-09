#pragma once

#include "alpine/support/common.hpp"

#include <iterator>

namespace alpine {

/// Base for nodes stored in an intrusive_list. The list never owns its nodes.
template <typename T>
class ilist_node {
public:
    [[nodiscard]] T* prev_node() const { return prev_; }
    [[nodiscard]] T* next_node() const { return next_; }

private:
    template <typename>
    friend class intrusive_list;

    T* prev_ = nullptr;
    T* next_ = nullptr;
};

/// A doubly linked list threaded through ilist_node. O(1) insert and erase anywhere.
template <typename T>
class intrusive_list {
public:
    template <typename Node>
    class basic_iterator {
    public:
        using iterator_category = std::bidirectional_iterator_tag;
        using value_type = Node;
        using difference_type = std::ptrdiff_t;
        using pointer = Node*;
        using reference = Node&;

        basic_iterator() = default;
        basic_iterator(Node* node, const intrusive_list* list) : node_(node), list_(list) {}

        Node& operator*() const { return *node_; }
        Node* operator->() const { return node_; }
        basic_iterator& operator++() {
            node_ = node_->next_node();
            return *this;
        }
        basic_iterator operator++(int) {
            basic_iterator copy = *this;
            ++*this;
            return copy;
        }
        basic_iterator& operator--() {
            node_ = node_ == nullptr ? list_->back() : node_->prev_node();
            return *this;
        }
        basic_iterator operator--(int) {
            basic_iterator copy = *this;
            --*this;
            return copy;
        }
        bool operator==(const basic_iterator& other) const { return node_ == other.node_; }

        [[nodiscard]] Node* get() const { return node_; }

    private:
        Node* node_ = nullptr;
        const intrusive_list* list_ = nullptr;
    };

    using iterator = basic_iterator<T>;
    using const_iterator = basic_iterator<const T>;

    [[nodiscard]] bool empty() const { return head_ == nullptr; }
    [[nodiscard]] usize size() const { return size_; }
    [[nodiscard]] T* front() const { return head_; }
    [[nodiscard]] T* back() const { return tail_; }

    iterator begin() { return {head_, this}; }
    iterator end() { return {nullptr, this}; }
    const_iterator begin() const { return {head_, this}; }
    const_iterator end() const { return {nullptr, this}; }

    void push_back(T* node) { insert_before(nullptr, node); }
    void push_front(T* node) { insert_before(head_, node); }

    /// Inserts node before position. A null position appends.
    void insert_before(T* position, T* node) {
        ALPINE_ASSERT(node->prev_ == nullptr && node->next_ == nullptr);
        if (position == nullptr) {
            node->prev_ = tail_;
            if (tail_ != nullptr) {
                tail_->next_ = node;
            } else {
                head_ = node;
            }
            tail_ = node;
        } else {
            node->next_ = position;
            node->prev_ = position->prev_;
            if (position->prev_ != nullptr) {
                position->prev_->next_ = node;
            } else {
                head_ = node;
            }
            position->prev_ = node;
        }
        ++size_;
    }

    void insert_after(T* position, T* node) { insert_before(position->next_, node); }

    void remove(T* node) {
        if (node->prev_ != nullptr) {
            node->prev_->next_ = node->next_;
        } else {
            head_ = node->next_;
        }
        if (node->next_ != nullptr) {
            node->next_->prev_ = node->prev_;
        } else {
            tail_ = node->prev_;
        }
        node->prev_ = nullptr;
        node->next_ = nullptr;
        --size_;
    }

private:
    T* head_ = nullptr;
    T* tail_ = nullptr;
    usize size_ = 0;
};

} // namespace alpine
