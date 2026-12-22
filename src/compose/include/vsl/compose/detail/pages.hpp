#pragma once
#include <algorithm>
#include <cstddef>
#include <iterator>
#include <memory>
#include <vector>
#include <utility>

namespace vsl::compose::detail {
// Mutate a staged root only. Counts support positional edits, high keys support sorted lookup.
template<class T, size_t Capacity>
class Pages {
    struct Node;
    using Ptr = std::shared_ptr<Node>;
    static constexpr size_t fanout = 32;
    struct Node {
        std::vector<T> data;
        std::vector<Ptr> children;
        size_t count = 0;
        const Node* last_leaf = nullptr;
        const T& last() const { return last_leaf ? last_leaf->data.back() : data.back(); }
        void refresh() {
            count = data.size();
            for (auto& child : children) count += child->count;
            if (!children.empty()) {
                auto& tail = children.back();
                last_leaf = tail->last_leaf ? tail->last_leaf : tail.get();
            }
        }
        size_t locate(size_t& pos) const {
            size_t i = 0;
            while (i+1 < children.size() && pos >= children[i]->count) pos -= children[i++]->count;
            return i;
        }
    };
    Ptr root_;
    // Single-threaded COW: callers must synchronize cross-thread snapshot handoff.
    static Node& writable(Ptr& p) {
        if (p.use_count() != 1) p = std::make_shared<Node>(*p);
        return *p;
    }
    template<class V> static void split(V& a, V& b) {
        auto mid = a.begin()+a.size()/2;
        b.assign(std::make_move_iterator(mid),std::make_move_iterator(a.end()));
        a.erase(mid,a.end());
    }
    static Ptr write(Ptr& p, size_t pos, T&& value, bool replace) {
        auto& n = writable(p);
        Ptr right;
        if (n.children.empty()) {
            if (replace) n.data[pos] = std::move(value);
            else if (n.data.size() == Capacity) {
                right = std::make_shared<Node>();
                if (pos < Capacity) split(n.data,right->data);
                if (pos < n.data.size()) n.data.insert(n.data.begin()+pos,std::move(value));
                else right->data.insert(right->data.begin()+(pos-n.data.size()),std::move(value));
            } else n.data.insert(n.data.begin()+pos,std::move(value));
        } else {
            auto i = n.locate(pos);
            if (auto sibling = write(n.children[i],pos,std::move(value),replace))
                n.children.insert(n.children.begin()+i+1,std::move(sibling));
            if (n.children.size() > fanout) {
                right = std::make_shared<Node>();
                split(n.children,right->children);
            }
        }
        n.refresh();
        if (right) right->refresh();
        return right;
    }
    static void remove(Ptr& p, size_t pos) {
        auto& n = writable(p);
        auto& children = n.children;
        if (children.empty()) n.data.erase(n.data.begin()+pos);
        else {
            auto i = n.locate(pos);
            remove(children[i],pos);
            if (!children[i]->count) children.erase(children.begin()+i);
            else if (children.size()>1) {
                if (i) --i;
                auto& a = children[i];
                const auto& b = *children[i+1];
                if (a->data.size()+b.data.size() <= Capacity &&
                    a->children.size()+b.children.size() <= fanout) {
                    auto& left = writable(a);
                    left.data.insert(left.data.end(),b.data.begin(),b.data.end());
                    left.children.insert(left.children.end(),b.children.begin(),b.children.end());
                    left.refresh();
                    children.erase(children.begin()+i+1);
                }
            }
        }
        n.refresh();
    }
public:
    size_t size() const { return root_ ? root_->count : 0; }
    bool empty() const { return !root_; }
    const T& operator[](size_t pos) const {
        auto n = root_.get();
        while (!n->children.empty()) n = n->children[n->locate(pos)].get();
        return n->data[pos];
    }
    size_t position(const T& value) const {
        size_t offset = 0;
        auto scan = [&](auto&& self, const Node& n) -> bool {
            for (auto& child : n.children) if (self(self,*child)) return true;
            auto it = std::find(n.data.begin(),n.data.end(),value);
            offset += it-n.data.begin();
            return it != n.data.end();
        };
        if (root_) scan(scan,*root_);
        return offset;
    }
    template<class F> void each(F&& visit) const {
        auto walk = [&](auto&& self, const Node& n) -> void {
            for (auto& child : n.children) self(self,*child);
            for (auto& item : n.data) visit(item);
        };
        if (root_) walk(walk,*root_);
    }
    void insert(size_t pos, T value) {
        if (!root_) root_ = std::make_shared<Node>();
        if (auto right = write(root_,pos,std::move(value),false)) {
            auto parent = std::make_shared<Node>();
            parent->children = {root_,std::move(right)};
            parent->refresh();
            root_ = std::move(parent);
        }
    }
    void erase(size_t pos) {
        remove(root_,pos);
        if (!root_->count) root_.reset();
        while (root_ && root_->children.size()==1) {
            auto child = root_->children.front();
            root_ = std::move(child);
        }
    }
    template<class K> const T* find(const K& key, size_t* rank = nullptr) const {
        if (rank) *rank = 0;
        if (!root_) return nullptr;
        auto n = root_.get();
        if (n->last().first < key) {
            if (rank) *rank = size();
            return nullptr;
        }
        while (!n->children.empty()) {
            auto it = std::lower_bound(n->children.begin(),n->children.end(),key,
                [](const Ptr& p, const K& k) { return p->last().first < k; });
            if (rank) for (auto i = n->children.begin(); i != it; ++i) *rank += (*i)->count;
            n = it->get();
        }
        auto it = std::lower_bound(n->data.begin(),n->data.end(),key,
            [](const T& item, const K& k) { return item.first < k; });
        if (rank) *rank += it-n->data.begin();
        return it->first == key ? &*it : nullptr;
    }
    void put(T item) {
        size_t pos = 0;
        if (find(item.first,&pos)) write(root_,pos,std::move(item),true);
        else insert(pos,std::move(item));
    }
    template<class K> void drop(const K& key) {
        size_t pos = 0;
        if (find(key,&pos)) erase(pos);
    }
};
} // namespace vsl::compose::detail
