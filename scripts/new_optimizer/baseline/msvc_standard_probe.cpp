#include <cstddef>
#include <type_traits>

// Reproduce the existing skiplist header's language-version guard.
#if __cplusplus < 201103L
#define nullptr NULL
#endif

static_assert(__cplusplus >= 201703L, "C++17 version macro is required");
static_assert(std::is_same<decltype(nullptr), std::nullptr_t>::value, "nullptr must retain its native type");
