// RmlUi's configuration file (RMLUI_CUSTOM_CONFIGURATION_FILE, set in plugin.toml): RmlUi's own Config.h, with the
// standard headers RmlUi uses that RoPluginAccess.h does not pre-include read first with `private`/`protected`
// restored, so the standard library's classes keep their access (and decorated names) in CustomUI as everywhere else.
// Every RmlUi header includes Config.h before any of these, so this is their first inclusion in each source.
#pragma once

#pragma push_macro("private")
#pragma push_macro("protected")
#undef private
#undef protected
#include <bitset>
#include <cfloat>
#include <clocale>
#include <list>
#include <numeric>
#include <queue>
#include <stack>
#include <stdexcept>
#include <type_traits>
#include <typeinfo>
#include <variant>
#pragma pop_macro("protected")
#pragma pop_macro("private")

// RmlUi's default configuration, as in its Config.h.
#include <array>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <queue>
#include <stack>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef RMLUI_NO_THIRDPARTY_CONTAINERS
	#include <set>
	#include <unordered_set>
#else
	#include <RmlUi/Core/Containers/itlib/flat_map.hpp>
	#include <RmlUi/Core/Containers/itlib/flat_set.hpp>
	#include <RmlUi/Core/Containers/robin_hood.h>
#endif // RMLUI_NO_THIRDPARTY_CONTAINERS

namespace Rml {

// Default matrix type to be used. This alias may be set to ColumnMajorMatrix4f or RowMajorMatrix4f. This alias can not
    // be set here because matrix types are defined after this include in Core/Types.h.
#ifdef RMLUI_MATRIX_ROW_MAJOR
	#define RMLUI_MATRIX4_TYPE RowMajorMatrix4f
#else
	#define RMLUI_MATRIX4_TYPE ColumnMajorMatrix4f
#endif

// A way to disable 'final' specified for Rml::Releaser class. It breaks EASTL.
#define RMLUI_RELEASER_FINAL final

// Containers types.
template <typename T>
using Vector = std::vector<T>;
template <typename T, size_t N = 1>
using Array = std::array<T, N>;
template <typename T>
using Stack = std::stack<T>;
template <typename T>
using List = std::list<T>;
template <typename T>
using Queue = std::queue<T>;
template <typename T1, typename T2>
using Pair = std::pair<T1, T2>;
template <typename Key, typename Value>
using StableMap = std::map<Key, Value>;
template <typename Key, typename Value>
using StableUnorderedMap = std::unordered_map<Key, Value>;
template <typename Key, typename Value>
using UnorderedMultimap = std::unordered_multimap<Key, Value>;

#ifdef RMLUI_NO_THIRDPARTY_CONTAINERS
template <typename Key, typename Value>
using UnorderedMap = std::unordered_map<Key, Value>;
template <typename Key, typename Value>
using SmallUnorderedMap = UnorderedMap<Key, Value>;
template <typename Key, typename Value>
using SmallOrderedMap = StableMap<Key, Value>;
template <typename T>
using UnorderedSet = std::unordered_set<T>;
template <typename T>
using SmallUnorderedSet = std::unordered_set<T>;
template <typename T>
using SmallOrderedSet = std::set<T>;
#else
template <typename Key, typename Value>
using UnorderedMap = robin_hood::unordered_flat_map<Key, Value>;
template <typename Key, typename Value>
using SmallUnorderedMap = itlib::flat_map<Key, Value>;
template <typename Key, typename Value>
using SmallOrderedMap = itlib::flat_map<Key, Value>;
template <typename T>
using UnorderedSet = robin_hood::unordered_flat_set<T>;
template <typename T>
using SmallUnorderedSet = itlib::flat_set<T>;
template <typename T>
using SmallOrderedSet = itlib::flat_set<T>;
#endif // RMLUI_NO_THIRDPARTY_CONTAINERS

// Utilities.
template <typename T>
using Hash = std::hash<T>;
template <typename T>
using Function = std::function<T>;
template <typename Iterator>
inline std::move_iterator<Iterator> MakeMoveIterator(Iterator it)
{
return std::make_move_iterator(it);
}

// Strings.
using String = std::string;
using StringList = Vector<String>;

// Smart pointer types.
template <typename T>
using UniquePtr = std::unique_ptr<T>;
template <typename T>
class Releaser;
template <typename T>
using UniqueReleaserPtr = std::unique_ptr<T, Releaser<T>>;
template <typename T>
using SharedPtr = std::shared_ptr<T>;
template <typename T>
using WeakPtr = std::weak_ptr<T>;
template <typename T, typename... Args>
inline SharedPtr<T> MakeShared(Args&&... args)
{
return std::make_shared<T, Args...>(std::forward<Args>(args)...);
}
template <typename T, typename... Args>
inline UniquePtr<T> MakeUnique(Args&&... args)
{
return std::make_unique<T, Args...>(std::forward<Args>(args)...);
}

} // namespace Rml

