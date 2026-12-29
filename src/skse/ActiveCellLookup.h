#pragma once

#include <type_traits>

namespace snan::skse::activecell {
// BSTSet<NiPointer<T>> has no heterogeneous find. Its hash and equality
// operate on the stored address by const reference. Restrict the borrowed
// search key to this call, including unwinding. Never construct a pointer
// from a saved integer, attach the object, or release it from the renderer.
// The caller holds the cell lock until it has validated the returned entry.
template<class Set>
auto FindCellReference(const Set& refs, typename Set::key_type::element_type* current)
    -> typename Set::const_iterator {
    using Pointer = typename Set::key_type;
    using Iterator = typename Set::const_iterator;
    static_assert(std::is_nothrow_default_constructible_v<Pointer>);
    static_assert(requires { static_cast<Iterator (Set::*)(const Pointer&) const>(&Set::find); });
    if (!current) return refs.end();
    struct SearchKey final : private Pointer {
        explicit SearchKey(typename Pointer::element_type* value) noexcept { this->_ptr = value; }
        SearchKey(const SearchKey&) = delete;
        SearchKey& operator=(const SearchKey&) = delete;
        ~SearchKey() { this->_ptr = nullptr; }
        Iterator Find(const Set& set) const { return set.find(static_cast<const Pointer&>(*this)); }
    };
    return SearchKey(current).Find(refs);
}
} // namespace snan::skse::activecell
