#!/usr/bin/env python3
"""Stage a self-contained Silt OS AArch64 cross-compile SDK in build/sdk/."""

from __future__ import annotations

import argparse
import hashlib
import os
from pathlib import Path
import shutil
import stat
import subprocess
import sys
import tarfile
import tempfile
import urllib.request


XPACK_BIN = Path("/home/cv2/.local/share/toolchains/xpack-aarch64-none-elf-gcc-15.2.1-1.1/bin")


def _copy_tree_contents(src: Path, dst: Path) -> None:
    dst.mkdir(parents=True, exist_ok=True)
    for item in src.iterdir():
        target = dst / item.name
        if item.is_symlink():
            if target.exists() or target.is_symlink():
                target.unlink()
            os.symlink(os.readlink(item), target)
        elif item.is_dir():
            _copy_tree_contents(item, target)
        else:
            shutil.copy2(item, target)


def _symlink(target: str, link_path: Path) -> None:
    if link_path.exists() or link_path.is_symlink():
        link_path.unlink()
    os.symlink(target, link_path)


def _write_exec(path: Path, content: str) -> None:
    path.write_text(content, encoding="utf-8")
    path.chmod(0o755)


def _stage_cxx_headers(cxx_inc: Path) -> None:
    headers: dict[str, str] = {
        "cstddef": """#pragma once
#include <stddef.h>
namespace std {
using ::ptrdiff_t;
using ::size_t;
using ::max_align_t;
using nullptr_t = decltype(nullptr);
}
""",
        "cstdint": """#pragma once
#include <stdint.h>
namespace std {
using ::int8_t; using ::int16_t; using ::int32_t; using ::int64_t;
using ::uint8_t; using ::uint16_t; using ::uint32_t; using ::uint64_t;
using ::int_least8_t; using ::int_least16_t; using ::int_least32_t; using ::int_least64_t;
using ::uint_least8_t; using ::uint_least16_t; using ::uint_least32_t; using ::uint_least64_t;
using ::int_fast8_t; using ::int_fast16_t; using ::int_fast32_t; using ::int_fast64_t;
using ::uint_fast8_t; using ::uint_fast16_t; using ::uint_fast32_t; using ::uint_fast64_t;
using ::intptr_t; using ::uintptr_t; using ::intmax_t; using ::uintmax_t;
}
""",
        "cstdlib": """#pragma once
#include <stdlib.h>
namespace std {
using ::size_t;
using ::malloc; using ::calloc; using ::realloc; using ::free;
using ::abort; using ::exit; using ::_Exit; using ::atexit;
using ::atoi; using ::atol; using ::atoll; using ::atof;
using ::strtol; using ::strtoul; using ::strtoll; using ::strtoull;
using ::strtod; using ::strtof;
using ::bsearch; using ::qsort;
using ::abs; using ::labs; using ::llabs;
using ::div; using ::ldiv; using ::lldiv;
using ::div_t; using ::ldiv_t; using ::lldiv_t;
using ::getenv;
inline long abs(long x) { return ::labs(x); }
inline long long abs(long long x) { return ::llabs(x); }
}
""",
        "cstdio": """#pragma once
#include <stdio.h>
namespace std {
using ::FILE; using ::size_t; using ::fpos_t;
using ::fopen; using ::freopen; using ::fclose; using ::fflush;
using ::fread; using ::fwrite; using ::fseek; using ::ftell; using ::rewind;
using ::feof; using ::ferror; using ::clearerr;
using ::fgetc; using ::fgets; using ::fputc; using ::fputs;
using ::getc; using ::getchar; using ::putc; using ::putchar; using ::puts;
using ::ungetc; using ::printf; using ::fprintf; using ::sprintf; using ::snprintf;
using ::vprintf; using ::vfprintf; using ::vsprintf; using ::vsnprintf;
using ::scanf; using ::fscanf; using ::sscanf;
using ::perror; using ::remove; using ::rename;
}
""",
        "cstring": """#pragma once
#include <string.h>
namespace std {
using ::size_t;
using ::memcpy; using ::memmove; using ::memset; using ::memcmp; using ::memchr;
using ::strcpy; using ::strncpy; using ::strcat; using ::strncat;
using ::strcmp; using ::strncmp; using ::strcoll; using ::strxfrm;
using ::strchr; using ::strrchr; using ::strcspn; using ::strspn;
using ::strpbrk; using ::strstr; using ::strtok; using ::strlen; using ::strerror;
}
""",
        "cmath": """#pragma once
#include <math.h>
#include <stdlib.h>
#ifdef isnan
#undef isnan
#endif
#ifdef isinf
#undef isinf
#endif
#ifdef isfinite
#undef isfinite
#endif
#ifdef signbit
#undef signbit
#endif
namespace std {
using ::acos; using ::acosf; using ::asin; using ::asinf;
using ::atan; using ::atanf; using ::atan2; using ::atan2f;
using ::ceil; using ::ceilf; using ::cos; using ::cosf;
using ::cosh; using ::coshf; using ::exp; using ::expf;
using ::fabs; using ::fabsf; using ::floor; using ::floorf;
using ::fmod; using ::fmodf; using ::frexp; using ::frexpf;
using ::ldexp; using ::ldexpf; using ::log; using ::logf;
using ::log10; using ::log10f; using ::log2; using ::log2f;
using ::modf; using ::modff; using ::pow; using ::powf;
using ::sin; using ::sinf; using ::sinh; using ::sinhf;
using ::sqrt; using ::sqrtf; using ::tan; using ::tanf;
using ::tanh; using ::tanhf; using ::round; using ::roundf;
using ::trunc; using ::truncf; using ::copysign; using ::copysignf;
using ::lrint; using ::lrintf; using ::lround; using ::lroundf;
using ::scalbn; using ::scalbnf; using ::hypot; using ::hypotf;
using ::fma; using ::fmaf; using ::fmin; using ::fminf; using ::fmax; using ::fmaxf;
inline float abs(float x) { return ::fabsf(x); }
inline double abs(double x) { return ::fabs(x); }
inline long double abs(long double x) { return ::fabsl(x); }
inline float floor(float x) { return ::floorf(x); }
inline float ceil(float x) { return ::ceilf(x); }
inline float round(float x) { return ::roundf(x); }
inline float trunc(float x) { return ::truncf(x); }
inline float sqrt(float x) { return ::sqrtf(x); }
inline float pow(float x, float y) { return ::powf(x, y); }
inline float sin(float x) { return ::sinf(x); }
inline float cos(float x) { return ::cosf(x); }
inline float tan(float x) { return ::tanf(x); }
inline float atan2(float y, float x) { return ::atan2f(y, x); }
inline float fmod(float x, float y) { return ::fmodf(x, y); }
inline float copysign(float x, float y) { return ::copysignf(x, y); }
inline float exp(float x) { return ::expf(x); }
inline float log(float x) { return ::logf(x); }
inline float log2(float x) { return ::log2f(x); }
inline bool isnan(float x) { return __builtin_isnan(x); }
inline bool isnan(double x) { return __builtin_isnan(x); }
inline bool isnan(long double x) { return __builtin_isnan(x); }
inline bool isinf(float x) { return __builtin_isinf(x); }
inline bool isinf(double x) { return __builtin_isinf(x); }
inline bool isinf(long double x) { return __builtin_isinf(x); }
inline bool isfinite(float x) { return __builtin_isfinite(x); }
inline bool isfinite(double x) { return __builtin_isfinite(x); }
inline bool isfinite(long double x) { return __builtin_isfinite(x); }
inline bool signbit(float x) { return __builtin_signbit(x); }
inline bool signbit(double x) { return __builtin_signbit(x); }
inline bool signbit(long double x) { return __builtin_signbit(x); }
}
""",
        "climits": """#pragma once
#include <limits.h>
""",
        "cfloat": """#pragma once
#include <float.h>
""",
        "cstdarg": """#pragma once
#include <stdarg.h>
namespace std { using ::va_list; }
""",
        "cerrno": """#pragma once
#include <errno.h>
""",
        "ctime": """#pragma once
#include <time.h>
namespace std {
using ::clock_t; using ::time_t; using ::tm; using ::timespec;
using ::clock; using ::difftime; using ::mktime; using ::time;
using ::asctime; using ::ctime; using ::gmtime; using ::localtime; using ::strftime;
}
""",
        "cassert": """#pragma once
#include <assert.h>
""",
        "cinttypes": """#pragma once
#include <inttypes.h>
""",
        "cwchar": """#pragma once
#include <wchar.h>
namespace std { using ::wchar_t; using ::wint_t; using ::mbstate_t; }
""",
        "new": """#pragma once
#include <cstddef>
namespace std {
struct nothrow_t { explicit nothrow_t() = default; };
extern const nothrow_t nothrow;
enum class align_val_t : size_t {};
}
void* operator new(std::size_t size);
void* operator new[](std::size_t size);
void* operator new(std::size_t size, const std::nothrow_t&) noexcept;
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept;
void operator delete(void* ptr) noexcept;
void operator delete[](void* ptr) noexcept;
void operator delete(void* ptr, std::size_t size) noexcept;
void operator delete[](void* ptr, std::size_t size) noexcept;
void operator delete(void* ptr, const std::nothrow_t&) noexcept;
void operator delete[](void* ptr, const std::nothrow_t&) noexcept;
inline void* operator new(std::size_t, void* p) noexcept { return p; }
inline void* operator new[](std::size_t, void* p) noexcept { return p; }
inline void operator delete(void*, void*) noexcept {}
inline void operator delete[](void*, void*) noexcept {}
""",
        "initializer_list": """#pragma once
#include <cstddef>
namespace std {
template <class T>
class initializer_list {
public:
    using value_type = T;
    using reference = const T&;
    using const_reference = const T&;
    using size_type = size_t;
    using iterator = const T*;
    using const_iterator = const T*;
private:
    const T* _M_array;
    size_t _M_len;
    constexpr initializer_list(const T* p, size_t l) noexcept : _M_array(p), _M_len(l) {}
public:
    constexpr initializer_list() noexcept : _M_array(nullptr), _M_len(0) {}
    constexpr size_t size() const noexcept { return _M_len; }
    constexpr const T* begin() const noexcept { return _M_array; }
    constexpr const T* end() const noexcept { return _M_array + _M_len; }
};
}
""",
        "type_traits": """#pragma once
#include <cstddef>
namespace std {
template <class T, T v>
struct integral_constant {
    static constexpr T value = v;
    using value_type = T;
    using type = integral_constant;
    constexpr operator value_type() const noexcept { return value; }
    constexpr value_type operator()() const noexcept { return value; }
};
using true_type = integral_constant<bool, true>;
using false_type = integral_constant<bool, false>;
template <bool B> using bool_constant = integral_constant<bool, B>;

template <class...> using void_t = void;

template <bool B, class T = void> struct enable_if {};
template <class T> struct enable_if<true, T> { using type = T; };
template <bool B, class T = void> using enable_if_t = typename enable_if<B, T>::type;

template <bool B, class T, class F> struct conditional { using type = T; };
template <class T, class F> struct conditional<false, T, F> { using type = F; };
template <bool B, class T, class F> using conditional_t = typename conditional<B, T, F>::type;

template <class T, class U> struct is_same : false_type {};
template <class T> struct is_same<T, T> : true_type {};
template <class T, class U> inline constexpr bool is_same_v = is_same<T, U>::value;

template <class T> struct remove_const { using type = T; };
template <class T> struct remove_const<const T> { using type = T; };
template <class T> using remove_const_t = typename remove_const<T>::type;

template <class T> struct remove_volatile { using type = T; };
template <class T> struct remove_volatile<volatile T> { using type = T; };
template <class T> using remove_volatile_t = typename remove_volatile<T>::type;

template <class T> struct remove_cv { using type = remove_volatile_t<remove_const_t<T>>; };
template <class T> using remove_cv_t = typename remove_cv<T>::type;

template <class T> struct remove_reference { using type = T; };
template <class T> struct remove_reference<T&> { using type = T; };
template <class T> struct remove_reference<T&&> { using type = T; };
template <class T> using remove_reference_t = typename remove_reference<T>::type;

template <class T> struct remove_cvref { using type = remove_cv_t<remove_reference_t<T>>; };
template <class T> using remove_cvref_t = typename remove_cvref<T>::type;

template <class T> struct remove_pointer { using type = T; };
template <class T> struct remove_pointer<T*> { using type = T; };
template <class T> struct remove_pointer<T* const> { using type = T; };
template <class T> struct remove_pointer<T* volatile> { using type = T; };
template <class T> struct remove_pointer<T* const volatile> { using type = T; };
template <class T> using remove_pointer_t = typename remove_pointer<T>::type;

template <class T> struct add_lvalue_reference { using type = T&; };
template <> struct add_lvalue_reference<void> { using type = void; };
template <class T> struct add_rvalue_reference { using type = T&&; };
template <> struct add_rvalue_reference<void> { using type = void; };

template <class T> struct is_const : false_type {};
template <class T> struct is_const<const T> : true_type {};
template <class T> inline constexpr bool is_const_v = is_const<T>::value;

template <class T> struct is_lvalue_reference : false_type {};
template <class T> struct is_lvalue_reference<T&> : true_type {};
template <class T> struct is_rvalue_reference : false_type {};
template <class T> struct is_rvalue_reference<T&&> : true_type {};
template <class T> struct is_reference : bool_constant<is_lvalue_reference<T>::value || is_rvalue_reference<T>::value> {};

template <class T> struct is_pointer_helper : false_type {};
template <class T> struct is_pointer_helper<T*> : true_type {};
template <class T> struct is_pointer : is_pointer_helper<remove_cv_t<T>> {};
template <class T> inline constexpr bool is_pointer_v = is_pointer<T>::value;

template <class T> struct is_void : is_same<void, remove_cv_t<T>> {};
template <class T> inline constexpr bool is_void_v = is_void<T>::value;

template <class T> struct is_array : false_type {};
template <class T> struct is_array<T[]> : true_type {};
template <class T, size_t N> struct is_array<T[N]> : true_type {};
template <class T> struct remove_extent { using type = T; };
template <class T> struct remove_extent<T[]> { using type = T; };
template <class T, size_t N> struct remove_extent<T[N]> { using type = T; };

template <class T> struct is_integral_helper : false_type {};
template <> struct is_integral_helper<bool> : true_type {};
template <> struct is_integral_helper<char> : true_type {};
template <> struct is_integral_helper<signed char> : true_type {};
template <> struct is_integral_helper<unsigned char> : true_type {};
template <> struct is_integral_helper<short> : true_type {};
template <> struct is_integral_helper<unsigned short> : true_type {};
template <> struct is_integral_helper<int> : true_type {};
template <> struct is_integral_helper<unsigned int> : true_type {};
template <> struct is_integral_helper<long> : true_type {};
template <> struct is_integral_helper<unsigned long> : true_type {};
template <> struct is_integral_helper<long long> : true_type {};
template <> struct is_integral_helper<unsigned long long> : true_type {};
template <class T> struct is_integral : is_integral_helper<remove_cv_t<T>> {};
template <class T> inline constexpr bool is_integral_v = is_integral<T>::value;

template <class T> struct is_floating_point_helper : false_type {};
template <> struct is_floating_point_helper<float> : true_type {};
template <> struct is_floating_point_helper<double> : true_type {};
template <> struct is_floating_point_helper<long double> : true_type {};
template <class T> struct is_floating_point : is_floating_point_helper<remove_cv_t<T>> {};
template <class T> inline constexpr bool is_floating_point_v = is_floating_point<T>::value;

template <class T> struct is_arithmetic : bool_constant<is_integral_v<T> || is_floating_point_v<T>> {};
template <class T> inline constexpr bool is_arithmetic_v = is_arithmetic<T>::value;

template <class T, bool = is_arithmetic_v<T>> struct is_signed_helper : bool_constant<T(-1) < T(0)> {};
template <class T> struct is_signed_helper<T, false> : false_type {};
template <class T> struct is_signed : is_signed_helper<remove_cv_t<T>> {};
template <class T> inline constexpr bool is_signed_v = is_signed<T>::value;

template <class T, bool = is_arithmetic_v<T>> struct is_unsigned_helper : bool_constant<T(0) < T(-1)> {};
template <class T> struct is_unsigned_helper<T, false> : false_type {};
template <class T> struct is_unsigned : is_unsigned_helper<remove_cv_t<T>> {};
template <class T> inline constexpr bool is_unsigned_v = is_unsigned<T>::value;

template <class T> struct is_enum : bool_constant<__is_enum(T)> {};
template <class T> struct is_class : bool_constant<__is_class(T)> {};
template <class T> struct is_union : bool_constant<__is_union(T)> {};
template <class T> struct is_trivially_copyable : bool_constant<__is_trivially_copyable(T)> {};
template <class T> inline constexpr bool is_trivially_copyable_v = is_trivially_copyable<T>::value;
template <class T> struct is_trivially_destructible : bool_constant<__is_trivially_destructible(T)> {};
template <class T> struct is_destructible : bool_constant<__is_destructible(T)> {};
template <class T, class... Args> struct is_trivially_constructible : bool_constant<__is_trivially_constructible(T, Args...)> {};
template <class T> struct is_trivially_default_constructible : is_trivially_constructible<T> {};
template <class T> struct is_trivially_copy_constructible : is_trivially_constructible<T, typename add_lvalue_reference<const T>::type> {};
template <class T> struct is_trivially_move_constructible : is_trivially_constructible<T, typename add_rvalue_reference<T>::type> {};
template <class T, class... Args> struct is_constructible : bool_constant<__is_constructible(T, Args...)> {};
template <class T> struct is_default_constructible : is_constructible<T> {};
template <class T> struct is_copy_constructible : is_constructible<T, typename add_lvalue_reference<const T>::type> {};
template <class T> struct is_move_constructible : is_constructible<T, typename add_rvalue_reference<T>::type> {};
template <class T, class U> struct is_assignable : bool_constant<__is_assignable(T, U)> {};
template <class T> struct is_copy_assignable : is_assignable<typename add_lvalue_reference<T>::type, typename add_lvalue_reference<const T>::type> {};
template <class T> struct is_move_assignable : is_assignable<typename add_lvalue_reference<T>::type, typename add_rvalue_reference<T>::type> {};
template <class T, class U> struct is_trivially_assignable : bool_constant<__is_trivially_assignable(T, U)> {};
template <class T> struct is_trivially_copy_assignable : is_trivially_assignable<typename add_lvalue_reference<T>::type, typename add_lvalue_reference<const T>::type> {};
template <class T> struct is_trivially_move_assignable : is_trivially_assignable<typename add_lvalue_reference<T>::type, typename add_rvalue_reference<T>::type> {};
template <class From, class To> struct is_convertible : bool_constant<__is_convertible(From, To)> {};
template <class Base, class Derived> struct is_base_of : bool_constant<__is_base_of(Base, Derived)> {};
template <class T> struct underlying_type { using type = __underlying_type(T); };
template <class T> using underlying_type_t = typename underlying_type<T>::type;

template <class T> struct decay {
private:
    using U = remove_reference_t<T>;
public:
    using type = conditional_t<is_array<U>::value, typename remove_extent<U>::type*, remove_cv_t<U>>;
};
template <class T> using decay_t = typename decay<T>::type;

template <class T> struct make_signed { using type = T; };
template <> struct make_signed<unsigned char> { using type = signed char; };
template <> struct make_signed<unsigned short> { using type = short; };
template <> struct make_signed<unsigned int> { using type = int; };
template <> struct make_signed<unsigned long> { using type = long; };
template <> struct make_signed<unsigned long long> { using type = long long; };
template <class T> using make_signed_t = typename make_signed<T>::type;

template <class T> struct make_unsigned { using type = T; };
template <> struct make_unsigned<signed char> { using type = unsigned char; };
template <> struct make_unsigned<char> { using type = unsigned char; };
template <> struct make_unsigned<short> { using type = unsigned short; };
template <> struct make_unsigned<int> { using type = unsigned int; };
template <> struct make_unsigned<long> { using type = unsigned long; };
template <> struct make_unsigned<long long> { using type = unsigned long long; };
template <class T> using make_unsigned_t = typename make_unsigned<T>::type;

template <size_t Len, size_t Align = alignof(max_align_t)>
struct aligned_storage {
    struct type { alignas(Align) unsigned char data[Len]; };
};
template <size_t Len, size_t Align = alignof(max_align_t)>
using aligned_storage_t = typename aligned_storage<Len, Align>::type;
}
""",
        "utility": """#pragma once
#include <type_traits>
namespace std {
template <class T>
constexpr remove_reference_t<T>&& move(T&& t) noexcept {
    return static_cast<remove_reference_t<T>&&>(t);
}
template <class T>
constexpr T&& forward(remove_reference_t<T>& t) noexcept {
    return static_cast<T&&>(t);
}
template <class T>
constexpr T&& forward(remove_reference_t<T>&& t) noexcept {
    return static_cast<T&&>(t);
}
template <class T>
typename add_rvalue_reference<T>::type declval() noexcept;
template <class T>
void swap(T& a, T& b) noexcept {
    T tmp = move(a);
    a = move(b);
    b = move(tmp);
}
template <class T1, class T2>
struct pair {
    T1 first;
    T2 second;
    constexpr pair() = default;
    constexpr pair(const T1& a, const T2& b) : first(a), second(b) {}
    template <class U1, class U2>
    constexpr pair(U1&& a, U2&& b) : first(forward<U1>(a)), second(forward<U2>(b)) {}
};
template <class T, T... Ints>
struct integer_sequence {
    using value_type = T;
    static constexpr size_t size() noexcept { return sizeof...(Ints); }
};
template <size_t... Ints>
using index_sequence = integer_sequence<size_t, Ints...>;
template <size_t N>
using make_index_sequence = __make_integer_seq<integer_sequence, size_t, N>;
}
""",
        "limits": """#pragma once
#include <climits>
#include <cfloat>
namespace std {
template <class T> struct numeric_limits {
    static constexpr bool is_specialized = false;
    static constexpr T min() noexcept { return T(); }
    static constexpr T max() noexcept { return T(); }
};
template <> struct numeric_limits<bool> {
    static constexpr bool is_specialized = true;
    static constexpr bool min() noexcept { return false; }
    static constexpr bool max() noexcept { return true; }
};
template <> struct numeric_limits<char> {
    static constexpr bool is_specialized = true;
    static constexpr char min() noexcept { return CHAR_MIN; }
    static constexpr char max() noexcept { return CHAR_MAX; }
};
template <> struct numeric_limits<signed char> {
    static constexpr bool is_specialized = true;
    static constexpr signed char min() noexcept { return SCHAR_MIN; }
    static constexpr signed char max() noexcept { return SCHAR_MAX; }
};
template <> struct numeric_limits<unsigned char> {
    static constexpr bool is_specialized = true;
    static constexpr unsigned char min() noexcept { return 0; }
    static constexpr unsigned char max() noexcept { return UCHAR_MAX; }
};
template <> struct numeric_limits<short> {
    static constexpr bool is_specialized = true;
    static constexpr short min() noexcept { return SHRT_MIN; }
    static constexpr short max() noexcept { return SHRT_MAX; }
};
template <> struct numeric_limits<unsigned short> {
    static constexpr bool is_specialized = true;
    static constexpr unsigned short min() noexcept { return 0; }
    static constexpr unsigned short max() noexcept { return USHRT_MAX; }
};
template <> struct numeric_limits<int> {
    static constexpr bool is_specialized = true;
    static constexpr int min() noexcept { return INT_MIN; }
    static constexpr int max() noexcept { return INT_MAX; }
};
template <> struct numeric_limits<unsigned int> {
    static constexpr bool is_specialized = true;
    static constexpr unsigned int min() noexcept { return 0; }
    static constexpr unsigned int max() noexcept { return UINT_MAX; }
};
template <> struct numeric_limits<long> {
    static constexpr bool is_specialized = true;
    static constexpr long min() noexcept { return LONG_MIN; }
    static constexpr long max() noexcept { return LONG_MAX; }
};
template <> struct numeric_limits<unsigned long> {
    static constexpr bool is_specialized = true;
    static constexpr unsigned long min() noexcept { return 0; }
    static constexpr unsigned long max() noexcept { return ULONG_MAX; }
};
template <> struct numeric_limits<long long> {
    static constexpr bool is_specialized = true;
    static constexpr long long min() noexcept { return LLONG_MIN; }
    static constexpr long long max() noexcept { return LLONG_MAX; }
};
template <> struct numeric_limits<unsigned long long> {
    static constexpr bool is_specialized = true;
    static constexpr unsigned long long min() noexcept { return 0; }
    static constexpr unsigned long long max() noexcept { return ULLONG_MAX; }
};
template <> struct numeric_limits<float> {
    static constexpr bool is_specialized = true;
    static constexpr float min() noexcept { return FLT_MIN; }
    static constexpr float max() noexcept { return FLT_MAX; }
    static constexpr float lowest() noexcept { return -FLT_MAX; }
    static constexpr float epsilon() noexcept { return FLT_EPSILON; }
    static constexpr float infinity() noexcept { return __builtin_huge_valf(); }
    static constexpr float quiet_NaN() noexcept { return __builtin_nanf(""); }
};
template <> struct numeric_limits<double> {
    static constexpr bool is_specialized = true;
    static constexpr double min() noexcept { return DBL_MIN; }
    static constexpr double max() noexcept { return DBL_MAX; }
    static constexpr double lowest() noexcept { return -DBL_MAX; }
    static constexpr double epsilon() noexcept { return DBL_EPSILON; }
    static constexpr double infinity() noexcept { return __builtin_huge_val(); }
    static constexpr double quiet_NaN() noexcept { return __builtin_nan(""); }
};
}
""",
        "algorithm": """#pragma once
#include <utility>
namespace std {
template <class T>
constexpr const T& min(const T& a, const T& b) { return (b < a) ? b : a; }
template <class T>
constexpr const T& max(const T& a, const T& b) { return (a < b) ? b : a; }
template <class T>
constexpr const T& clamp(const T& v, const T& lo, const T& hi) {
    return (v < lo) ? lo : (hi < v) ? hi : v;
}
}
""",
        "iterator": """#pragma once
#include <cstddef>
namespace std {
struct input_iterator_tag {};
struct output_iterator_tag {};
struct forward_iterator_tag : input_iterator_tag {};
struct bidirectional_iterator_tag : forward_iterator_tag {};
struct random_access_iterator_tag : bidirectional_iterator_tag {};
}
""",
        "functional": """#pragma once
#include <cstddef>
namespace std {
template <class T> struct hash;
template <> struct hash<bool> {
    size_t operator()(bool v) const noexcept { return static_cast<size_t>(v); }
};
template <> struct hash<char> {
    size_t operator()(char v) const noexcept { return static_cast<size_t>(v); }
};
template <> struct hash<int> {
    size_t operator()(int v) const noexcept { return static_cast<size_t>(v); }
};
template <> struct hash<unsigned int> {
    size_t operator()(unsigned int v) const noexcept { return static_cast<size_t>(v); }
};
template <> struct hash<long> {
    size_t operator()(long v) const noexcept { return static_cast<size_t>(v); }
};
template <> struct hash<unsigned long> {
    size_t operator()(unsigned long v) const noexcept { return static_cast<size_t>(v); }
};
template <class T> struct hash<T*> {
    size_t operator()(T* p) const noexcept { return reinterpret_cast<size_t>(p); }
};
template <class T = void> struct less {
    constexpr bool operator()(const T& a, const T& b) const { return a < b; }
};
template <> struct less<void> {
    template <class T, class U>
    constexpr auto operator()(T&& a, U&& b) const -> decltype(a < b) { return a < b; }
};
template <class T = void> struct equal_to {
    constexpr bool operator()(const T& a, const T& b) const { return a == b; }
};
}
""",
        "memory": """#pragma once
#include <cstddef>
#include <type_traits>
namespace std {
template <class T>
constexpr T* addressof(T& arg) noexcept {
    return __builtin_addressof(arg);
}
template <class T>
const T* addressof(const T&&) = delete;
}
""",
        "atomic": """#pragma once
#include <cstddef>
#include <cstdint>
namespace std {
enum memory_order {
    memory_order_relaxed = __ATOMIC_RELAXED,
    memory_order_consume = __ATOMIC_CONSUME,
    memory_order_acquire = __ATOMIC_ACQUIRE,
    memory_order_release = __ATOMIC_RELEASE,
    memory_order_acq_rel = __ATOMIC_ACQ_REL,
    memory_order_seq_cst = __ATOMIC_SEQ_CST
};
template <class T>
struct atomic {
    T _val;
    constexpr atomic() noexcept = default;
    constexpr atomic(T v) noexcept : _val(v) {}
    atomic(const atomic&) = delete;
    atomic& operator=(const atomic&) = delete;
    T load(memory_order m = memory_order_seq_cst) const noexcept {
        return __atomic_load_n(&_val, static_cast<int>(m));
    }
    void store(T v, memory_order m = memory_order_seq_cst) noexcept {
        __atomic_store_n(&_val, v, static_cast<int>(m));
    }
    T exchange(T v, memory_order m = memory_order_seq_cst) noexcept {
        return __atomic_exchange_n(&_val, v, static_cast<int>(m));
    }
    bool compare_exchange_weak(T& expected, T desired, memory_order s = memory_order_seq_cst, memory_order f = memory_order_seq_cst) noexcept {
        return __atomic_compare_exchange_n(&_val, &expected, desired, true, static_cast<int>(s), static_cast<int>(f));
    }
    bool compare_exchange_strong(T& expected, T desired, memory_order s = memory_order_seq_cst, memory_order f = memory_order_seq_cst) noexcept {
        return __atomic_compare_exchange_n(&_val, &expected, desired, false, static_cast<int>(s), static_cast<int>(f));
    }
    T fetch_add(T v, memory_order m = memory_order_seq_cst) noexcept {
        return __atomic_fetch_add(&_val, v, static_cast<int>(m));
    }
    T fetch_sub(T v, memory_order m = memory_order_seq_cst) noexcept {
        return __atomic_fetch_sub(&_val, v, static_cast<int>(m));
    }
    operator T() const noexcept { return load(); }
    T operator=(T v) noexcept { store(v); return v; }
    T operator++() noexcept { return fetch_add(1) + 1; }
    T operator++(int) noexcept { return fetch_add(1); }
    T operator--() noexcept { return fetch_sub(1) - 1; }
    T operator--(int) noexcept { return fetch_sub(1); }
};
inline void atomic_thread_fence(memory_order m) noexcept { __atomic_thread_fence(static_cast<int>(m)); }
}
""",
    }
    for name, body in headers.items():
        (cxx_inc / name).write_text(body, encoding="utf-8")


def _build_libcxx_min(sdk: Path, usr_inc: Path, cxx_inc: Path, clang_inc: Path, lib_dir: Path, ar_bin: Path) -> None:
    src = sdk / "libcxx_min.cpp"
    obj = sdk / "libcxx_min.o"
    archive = lib_dir / "libcxx_min.a"
    src.write_text("""#include <cstdint>
#include <cstdlib>
#include <new>

namespace std {
const nothrow_t nothrow{};
}

extern "C" {
void* __dso_handle __attribute__((visibility("hidden"))) = &__dso_handle;

void __cxa_pure_virtual(void) { __builtin_trap(); }
void __cxa_deleted_virtual(void) { __builtin_trap(); }

int __cxa_guard_acquire(uint64_t* g) {
    uint64_t v = __atomic_load_n(g, __ATOMIC_ACQUIRE);
    if (v & 1ULL) return 0;
    for (;;) {
        uint64_t expected = 0ULL;
        if (__atomic_compare_exchange_n(g, &expected, 0x100ULL, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            return 1;
        }
        v = __atomic_load_n(g, __ATOMIC_ACQUIRE);
        if (v & 1ULL) return 0;
        __builtin_arm_yield();
    }
}

void __cxa_guard_release(uint64_t* g) {
    __atomic_store_n(g, 1ULL, __ATOMIC_RELEASE);
}

void __cxa_guard_abort(uint64_t* g) {
    __atomic_store_n(g, 0ULL, __ATOMIC_RELEASE);
}
}

void* operator new(std::size_t size) {
    void* p = std::malloc(size ? size : 1);
    if (!p) __builtin_trap();
    return p;
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    return std::malloc(size ? size : 1);
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    return std::malloc(size ? size : 1);
}
void operator delete(void* ptr) noexcept { std::free(ptr); }
void operator delete[](void* ptr) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::size_t) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::size_t) noexcept { std::free(ptr); }
void operator delete(void* ptr, const std::nothrow_t&) noexcept { std::free(ptr); }
void operator delete[](void* ptr, const std::nothrow_t&) noexcept { std::free(ptr); }
""", encoding="utf-8")
    subprocess.run(
        [
            "/usr/bin/clang++",
            "--target=aarch64-linux-musl",
            "-march=armv8-a",
            "-mno-outline-atomics",
            "-fPIC",
            "-O2",
            "-fno-exceptions",
            "-fno-rtti",
            "-nostdinc",
            "-nostdinc++",
            "-isystem", str(cxx_inc),
            "-isystem", str(usr_inc),
            "-isystem", str(clang_inc),
            "-c", str(src),
            "-o", str(obj),
        ],
        check=True,
    )
    if archive.exists():
        archive.unlink()
    subprocess.run([str(ar_bin), "rcs", str(archive), str(obj)], check=True)
    src.unlink()
    obj.unlink()


def _stage_khronos_headers(usr_inc: Path) -> None:
    khr_dir = usr_inc / "KHR"
    egl_dir = usr_inc / "EGL"
    linux_dir = usr_inc / "linux"
    asm_dir = usr_inc / "asm"
    khr_dir.mkdir(parents=True, exist_ok=True)
    egl_dir.mkdir(parents=True, exist_ok=True)
    linux_dir.mkdir(parents=True, exist_ok=True)
    asm_dir.mkdir(parents=True, exist_ok=True)

    (asm_dir / "types.h").write_text("""#ifndef _SILT_ASM_TYPES_H
#define _SILT_ASM_TYPES_H
#include <linux/types.h>
#endif
""", encoding="utf-8")

    (asm_dir / "unistd.h").write_text("""#ifndef _SILT_ASM_UNISTD_H
#define _SILT_ASM_UNISTD_H
#include <bits/syscall.h>
#endif
""", encoding="utf-8")

    (asm_dir / "hwcap.h").write_text("""#ifndef _SILT_ASM_HWCAP_H
#define _SILT_ASM_HWCAP_H
#include <bits/hwcap.h>
#endif
""", encoding="utf-8")

    (linux_dir / "unistd.h").write_text("""#ifndef _SILT_LINUX_UNISTD_H
#define _SILT_LINUX_UNISTD_H
#define _LINUX_UNISTD_H_
#include <asm/unistd.h>
#endif
""", encoding="utf-8")

    (asm_dir / "ioctl.h").write_text("""#ifndef _SILT_ASM_IOCTL_H
#define _SILT_ASM_IOCTL_H
#define _IOC_NRBITS 8
#define _IOC_TYPEBITS 8
#define _IOC_SIZEBITS 14
#define _IOC_DIRBITS 2
#define _IOC_NRSHIFT 0
#define _IOC_TYPESHIFT (_IOC_NRSHIFT + _IOC_NRBITS)
#define _IOC_SIZESHIFT (_IOC_TYPESHIFT + _IOC_TYPEBITS)
#define _IOC_DIRSHIFT (_IOC_SIZESHIFT + _IOC_SIZEBITS)
#define _IOC_NONE 0U
#define _IOC_WRITE 1U
#define _IOC_READ 2U
#define _IOC(dir, type, nr, size) \\
    (((dir) << _IOC_DIRSHIFT) | ((type) << _IOC_TYPESHIFT) | ((nr) << _IOC_NRSHIFT) | ((size) << _IOC_SIZESHIFT))
#define _IO(type, nr) _IOC(_IOC_NONE, (type), (nr), 0)
#define _IOR(type, nr, size) _IOC(_IOC_READ, (type), (nr), sizeof(size))
#define _IOW(type, nr, size) _IOC(_IOC_WRITE, (type), (nr), sizeof(size))
#define _IOWR(type, nr, size) _IOC(_IOC_READ | _IOC_WRITE, (type), (nr), sizeof(size))
#define _IOC_DIR(nr) (((nr) >> _IOC_DIRSHIFT) & ((1U << _IOC_DIRBITS) - 1U))
#define _IOC_TYPE(nr) (((nr) >> _IOC_TYPESHIFT) & ((1U << _IOC_TYPEBITS) - 1U))
#define _IOC_NR(nr) (((nr) >> _IOC_NRSHIFT) & ((1U << _IOC_NRBITS) - 1U))
#define _IOC_SIZE(nr) (((nr) >> _IOC_SIZESHIFT) & ((1U << _IOC_SIZEBITS) - 1U))
#endif
""", encoding="utf-8")

    (linux_dir / "types.h").write_text("""#ifndef _SILT_LINUX_TYPES_H
#define _SILT_LINUX_TYPES_H
#define _LINUX_TYPES_H
#include <stddef.h>
#include <stdint.h>
typedef int8_t __s8;
typedef uint8_t __u8;
typedef int16_t __s16;
typedef uint16_t __u16;
typedef int32_t __s32;
typedef uint32_t __u32;
typedef int64_t __s64;
typedef uint64_t __u64;
#ifdef __SIZEOF_INT128__
typedef __signed__ __int128 __s128 __attribute__((aligned(16)));
typedef unsigned __int128 __u128 __attribute__((aligned(16)));
#endif
#define __bitwise
#define __bitwise__ __bitwise
typedef uint16_t __bitwise __le16;
typedef uint16_t __bitwise __be16;
typedef uint32_t __bitwise __le32;
typedef uint32_t __bitwise __be32;
typedef uint64_t __bitwise __le64;
typedef uint64_t __bitwise __be64;
typedef uint16_t __bitwise __sum16;
typedef uint32_t __bitwise __wsum;
typedef unsigned __bitwise __poll_t;
#define __aligned_u64 __u64 __attribute__((aligned(8)))
#define __aligned_s64 __s64 __attribute__((aligned(8)))
#define __aligned_be64 __be64 __attribute__((aligned(8)))
#define __aligned_le64 __le64 __attribute__((aligned(8)))
#include <linux/posix_types.h>
#endif
""", encoding="utf-8")

    (linux_dir / "futex.h").write_text("""#ifndef _SILT_LINUX_FUTEX_H
#define _SILT_LINUX_FUTEX_H
#include <linux/types.h>
#define FUTEX_WAIT 0
#define FUTEX_WAKE 1
#define FUTEX_WAIT_BITSET 9
#define FUTEX_WAKE_BITSET 10
#define FUTEX_PRIVATE_FLAG 128
#define FUTEX_CLOCK_REALTIME 256
#define FUTEX_WAIT_PRIVATE (FUTEX_WAIT | FUTEX_PRIVATE_FLAG)
#define FUTEX_WAKE_PRIVATE (FUTEX_WAKE | FUTEX_PRIVATE_FLAG)
#define FUTEX_BITSET_MATCH_ANY 0xffffffff
#endif
""", encoding="utf-8")

    (khr_dir / "khrplatform.h").write_text("""#ifndef __khrplatform_h_
#define __khrplatform_h_
#include <stdint.h>
#define KHRONOS_APICALL
#define KHRONOS_APIENTRY
#define KHRONOS_APIATTRIBUTES
typedef int32_t khronos_int32_t;
typedef uint32_t khronos_uint32_t;
typedef int64_t khronos_int64_t;
typedef uint64_t khronos_uint64_t;
typedef int8_t khronos_int8_t;
typedef uint8_t khronos_uint8_t;
typedef int16_t khronos_int16_t;
typedef uint16_t khronos_uint16_t;
typedef intptr_t khronos_intptr_t;
typedef uintptr_t khronos_uintptr_t;
typedef intptr_t khronos_ssize_t;
typedef uintptr_t khronos_usize_t;
typedef float khronos_float_t;
typedef uint64_t khronos_utime_nanoseconds_t;
typedef int64_t khronos_stime_nanoseconds_t;
#define KHRONOS_MAX_ENUM 0x7FFFFFFF
#define KHRONOS_SUPPORT_INT64 1
#define KHRONOS_SUPPORT_FLOAT 1
typedef enum {
    KHRONOS_FALSE = 0,
    KHRONOS_TRUE  = 1,
    KHRONOS_BOOLEAN_ENUM_FORCE_SIZE = KHRONOS_MAX_ENUM
} khronos_boolean_enum_t;
#endif
""", encoding="utf-8")

    (egl_dir / "eglplatform.h").write_text("""#ifndef __eglplatform_h_
#define __eglplatform_h_
#include <KHR/khrplatform.h>
#include <stdint.h>
#define EGLAPI KHRONOS_APICALL
#define EGLAPIENTRY KHRONOS_APIENTRY
#define EGLAPIENTRYP EGLAPIENTRY*
typedef void* EGLNativeDisplayType;
typedef uintptr_t EGLNativePixmapType;
typedef uintptr_t EGLNativeWindowType;
typedef EGLNativeDisplayType NativeDisplayType;
typedef EGLNativePixmapType NativePixmapType;
typedef EGLNativeWindowType NativeWindowType;
typedef khronos_int32_t EGLint;
#ifdef __cplusplus
#define EGL_CAST(type, value) (static_cast<type>(value))
#else
#define EGL_CAST(type, value) ((type)(value))
#endif
#endif
""", encoding="utf-8")


def _stage_pylib(silt_source: Path, sdk: Path) -> None:
    """Stage pure-Python build dependencies (MarkupSafe, Mako, Jinja2) into build/sdk/pylib/."""
    pylib = sdk / "pylib"
    if (
        (pylib / "mako" / "__init__.py").is_file()
        and (pylib / "markupsafe" / "__init__.py").is_file()
        and (pylib / "jinja2" / "__init__.py").is_file()
    ):
        return
    cache_dir = silt_source / "subprojects" / "packagecache"
    cache_dir.mkdir(parents=True, exist_ok=True)
    deps = [
        (
            "markupsafe-3.0.4.tar.gz",
            "https://files.pythonhosted.org/packages/38/9b/e422a865e1d5d57d0e509b4e0bf1c1a70a7f6382c29a5aa428df994c8bc8/markupsafe-3.0.4.tar.gz",
            "2e9ad7dd851bf45fab9f75cbff4cb493fee9979e8d8c7c9c3ee119022518edd6",
            "src/markupsafe",
            "markupsafe",
        ),
        (
            "mako-1.4.3.tar.gz",
            "https://files.pythonhosted.org/packages/5a/09/e07c4b5579a79f4b16f8d4f29f6c54514ac787c4ad506b8c4f28a0e6b0bf/mako-1.4.3.tar.gz",
            "cd6537fe88d5fec315c55c2f8529bc4ce7a9a352ad7db3eeaa6a66e2dd4ec37a",
            "mako",
            "mako",
        ),
        (
            "jinja2-3.1.6.tar.gz",
            "https://files.pythonhosted.org/packages/df/bf/f7da0350254c0ed7c72f3e33cef02e048281fec7ecec5f032d4aac52226b/jinja2-3.1.6.tar.gz",
            "0137fb05990d35f1275a587e9aee6d56da821fc83491a0fb838183be43f66d6d",
            "src/jinja2",
            "jinja2",
        ),
    ]
    if pylib.exists():
        shutil.rmtree(pylib)
    pylib.mkdir(parents=True, exist_ok=True)
    for fname, url, sha256, src_sub, dst_name in deps:
        arch = cache_dir / fname
        if not arch.exists():
            print(f"[sdk-pylib] Downloading {url}...")
            part = arch.with_suffix(f"{arch.suffix}.part.{os.getpid()}")
            try:
                urllib.request.urlretrieve(url, part)
            except Exception:
                subprocess.run(["curl", "-4", "-fsSL", "--retry", "3", "--retry-all-errors", "-o", str(part), url], check=True)
            part.replace(arch)
        actual = hashlib.sha256(arch.read_bytes()).hexdigest()
        if actual != sha256:
            raise ValueError(f"{fname}: sha256 mismatch: expected {sha256}, got {actual}")
        with tempfile.TemporaryDirectory(dir=sdk, prefix=".pylib-") as tmp:
            with tarfile.open(arch) as tf:
                tf.extractall(tmp, filter="data")
            root = next(Path(tmp).iterdir())
            shutil.copytree(root / src_sub, pylib / dst_name)


def _stage_sassc(silt_source: Path, silt_build: Path, bin_dir: Path) -> None:
    dst = bin_dir / "sassc"
    host_sassc = shutil.which("sassc")
    if host_sassc:
        _symlink(host_sassc, dst)
        return
    if dst.exists() and not dst.is_symlink():
        return

    cache_dir = silt_source / "subprojects" / "packagecache"
    cache_dir.mkdir(parents=True, exist_ok=True)
    sources = [
        ("libsass-3.6.6.tar.gz", "https://github.com/sass/libsass/archive/refs/tags/3.6.6.tar.gz"),
        ("sassc-3.6.2.tar.gz", "https://github.com/sass/sassc/archive/refs/tags/3.6.2.tar.gz"),
    ]
    archives = {}
    for fname, url in sources:
        arch = cache_dir / fname
        if not arch.exists():
            print(f"[sassc] Downloading {url}...")
            part = arch.with_suffix(f"{arch.suffix}.part.{os.getpid()}")
            urllib.request.urlretrieve(url, part)
            part.replace(arch)
        archives[fname] = arch

    work = silt_build / "host-sassc"
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True, exist_ok=True)

    for fname, arch in archives.items():
        with tarfile.open(arch) as tf:
            tf.extractall(work, filter="data")

    libsass_dir = next(work.glob("libsass-*"))
    sassc_dir = next(work.glob("sassc-*"))
    jobs = str(os.cpu_count() or 4)

    subprocess.run(
        ["make", "-C", str(libsass_dir), f"-j{jobs}", "CC=/usr/bin/clang", "CXX=/usr/bin/clang++", "BUILD=static"],
        check=True,
    )
    subprocess.run(
        [
            "make",
            "-C",
            str(sassc_dir),
            f"-j{jobs}",
            "CC=/usr/bin/clang",
            "CXX=/usr/bin/clang++",
            f"SASS_LIBSASS_PATH={libsass_dir}",
        ],
        check=True,
    )
    shutil.copy2(sassc_dir / "bin" / "sassc", dst)
    dst.chmod(0o755)


def stage_sdk(silt_source: Path, silt_build: Path) -> Path:
    silt_source = silt_source.resolve()
    silt_build = silt_build.resolve()
    sdk = silt_build / "sdk"
    usr_inc = sdk / "usr" / "include"
    lib_dir = sdk / "lib"
    pc_dir = lib_dir / "pkgconfig"
    bin_dir = sdk / "bin"

    for d in (usr_inc, lib_dir, pc_dir, bin_dir):
        d.mkdir(parents=True, exist_ok=True)

    # 1. musl headers
    musl_dir = silt_source / "vendor" / "musl-1.2.5"
    _copy_tree_contents(musl_dir / "include", usr_inc)
    _copy_tree_contents(musl_dir / "arch" / "generic" / "bits", usr_inc / "bits")
    _copy_tree_contents(musl_dir / "arch" / "aarch64" / "bits", usr_inc / "bits")
    _copy_tree_contents(silt_build / "ports" / "musl" / "gen_inc" / "bits", usr_inc / "bits")

    # 2. Base library headers
    # zlib
    shutil.copy2(silt_source / "vendor" / "zlib-1.3.1" / "zlib.h", usr_inc / "zlib.h")
    shutil.copy2(silt_source / "vendor" / "zlib-1.3.1" / "zconf.h", usr_inc / "zconf.h")

    # libffi
    shutil.copy2(silt_source / "ports" / "libffi" / "include" / "ffi.h", usr_inc / "ffi.h")
    shutil.copy2(silt_source / "vendor" / "libffi-3.4.6" / "src" / "aarch64" / "ffitarget.h", usr_inc / "ffitarget.h")

    # sqlite3
    shutil.copy2(silt_source / "vendor" / "sqlite-amalgamation-3540100" / "sqlite3.h", usr_inc / "sqlite3.h")
    shutil.copy2(silt_source / "vendor" / "sqlite-amalgamation-3540100" / "sqlite3ext.h", usr_inc / "sqlite3ext.h")

    # pixman
    pixman_inc = usr_inc / "pixman-1"
    pixman_inc.mkdir(parents=True, exist_ok=True)
    shutil.copy2(silt_source / "vendor" / "pixman-0.44.2" / "pixman" / "pixman.h", pixman_inc / "pixman.h")
    shutil.copy2(silt_source / "ports" / "pixman" / "include" / "pixman-version.h", pixman_inc / "pixman-version.h")

    # wayland
    for hdr in (silt_source / "vendor" / "wayland-1.26.0" / "src").glob("wayland-*.h"):
        shutil.copy2(hdr, usr_inc / hdr.name)
    for hdr in (silt_source / "vendor" / "wayland-1.26.0" / "egl").glob("wayland-egl*.h"):
        shutil.copy2(hdr, usr_inc / hdr.name)
    shutil.copy2(silt_source / "ports" / "wayland" / "include" / "wayland-version.h", usr_inc / "wayland-version.h")
    for hdr in (silt_build / "ports" / "wayland").glob("wayland-*-protocol.h"):
        shutil.copy2(hdr, usr_inc / hdr.name)

    # Freestanding Khronos KHR/khrplatform.h + EGL/eglplatform.h (for libepoxy EGL headers)
    _stage_khronos_headers(usr_inc)
    for asm_name in ("bitsperlong.h", "sockios.h", "posix_types.h"):
        host_asm = Path("/usr/include/asm-generic") / asm_name
        if host_asm.is_file():
            shutil.copy2(host_asm, usr_inc / "asm" / asm_name)
    for hdr_name in (
        "input.h",
        "input-event-codes.h",
        "dma-buf.h",
        "random.h",
        "ioctl.h",
        "irqnr.h",
        "libc-compat.h",
        "const.h",
        "stddef.h",
        "socket.h",
        "typelimits.h",
        "limits.h",
        "posix_types.h",
        "netlink.h",
        "rtnetlink.h",
        "if.h",
        "if_addr.h",
        "if_link.h",
        "if_ether.h",
        "neighbour.h",
        "sockios.h",
        "ethtool.h",
        "wireless.h",
        "magic.h",
        "videodev2.h",
        "v4l2-common.h",
        "v4l2-controls.h",
        "soundcard.h",
        "patchkey.h",
        "hdlc/ioctl.h",
    ):
        host_hdr = Path("/usr/include/linux") / hdr_name
        src_hdr = host_hdr if host_hdr.is_file() else (silt_source / "ports" / "weston" / "include" / "linux" / hdr_name)
        if src_hdr.is_file():
            dst_hdr = usr_inc / "linux" / hdr_name
            dst_hdr.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(src_hdr, dst_hdr)

    # libxkbcommon
    _copy_tree_contents(silt_source / "vendor" / "libxkbcommon-1.7.0" / "include" / "xkbcommon", usr_inc / "xkbcommon")

    # libressl (openssl/)
    _copy_tree_contents(silt_source / "vendor" / "libressl-4.4.1" / "include" / "openssl", usr_inc / "openssl")

    # Minimal freestanding C++ headers (for -fno-exceptions -fno-rtti ports like HarfBuzz)
    cxx_inc = usr_inc / "c++" / "silt"
    cxx_inc.mkdir(parents=True, exist_ok=True)
    _stage_cxx_headers(cxx_inc)

    # Convenience symlinks
    _symlink("usr/include", sdk / "include")
    _symlink("../lib", sdk / "usr" / "lib")

    # 3. Runtime shared objects & CRT objects
    lib_copies = [
        ("ldso/ld-silt.so.1", "ld-silt.so.1"),
        ("ports/musl/libmusl_silt.so.1", "libmusl_silt.so.1"),
        ("ports/musl/musl_crt0.o", "musl_crt0.o"),
        ("ports/musl/silt_musl_start.o", "silt_musl_start.o"),
        ("ports/zlib/libz.so.1", "libz.so.1"),
        ("ports/libffi/libffi.so.8", "libffi.so.8"),
        ("ports/sqlite3/libsqlite3.so.0", "libsqlite3.so.0"),
        ("ports/pixman/libpixman-1.so.0", "libpixman-1.so.0"),
        ("ports/wayland/libwayland-client.so.0", "libwayland-client.so.0"),
        ("ports/wayland/libwayland-server.so.0", "libwayland-server.so.0"),
        ("ports/wayland/libwayland-egl.so.1", "libwayland-egl.so.1"),
        ("ports/libxkbcommon/libxkbcommon.so.0", "libxkbcommon.so.0"),
        ("ports/libressl/libcrypto.so.1", "libcrypto.so.1"),
        ("ports/libressl/libssl.so.1", "libssl.so.1"),
    ]
    for rel_src, dst_name in lib_copies:
        src_file = silt_build / rel_src
        if not src_file.is_file():
            raise FileNotFoundError(f"missing build artifact: {src_file}")
        shutil.copy2(src_file, lib_dir / dst_name)

    dev_links = {
        "libz.so": "libz.so.1",
        "libffi.so": "libffi.so.8",
        "libsqlite3.so": "libsqlite3.so.0",
        "libpixman-1.so": "libpixman-1.so.0",
        "libwayland-client.so": "libwayland-client.so.0",
        "libwayland-server.so": "libwayland-server.so.0",
        "libwayland-egl.so": "libwayland-egl.so.1",
        "libxkbcommon.so": "libxkbcommon.so.0",
        "libcrypto.so": "libcrypto.so.1",
        "libssl.so": "libssl.so.1",
    }
    for link_name, target in dev_links.items():
        _symlink(target, lib_dir / link_name)

    (lib_dir / "libc.so").write_text("INPUT(libmusl_silt.so.1 ld-silt.so.1)\n", encoding="utf-8")

    # Empty archives for standard libs folded into libmusl_silt.so.1
    ar_bin = XPACK_BIN / "aarch64-none-elf-ar"
    for empty_lib in ("libm.a", "libpthread.a", "libdl.a", "librt.a", "libutil.a", "libresolv.a"):
        a_path = lib_dir / empty_lib
        if a_path.exists():
            a_path.unlink()
        subprocess.run([str(ar_bin), "rcs", str(a_path)], check=True)

    # libgcc.a
    gcc_bin = XPACK_BIN / "aarch64-none-elf-gcc"
    libgcc_src = Path(subprocess.check_output([str(gcc_bin), "-print-libgcc-file-name"], text=True).strip())
    shutil.copy2(libgcc_src, lib_dir / "libgcc.a")

    # 4. pkg-config files for base libraries
    pc_files = {
        "zlib.pc": (
            "prefix=/usr\nexec_prefix=${prefix}\nlibdir=/lib\nincludedir=/usr/include\n\n"
            "Name: zlib\nDescription: zlib compression library\nVersion: 1.3.1\n"
            "Libs: -L${libdir} -lz\nCflags: -I${includedir}\n"
        ),
        "libffi.pc": (
            "prefix=/usr\nexec_prefix=${prefix}\nlibdir=/lib\nincludedir=/usr/include\n\n"
            "Name: libffi\nDescription: Library supporting Foreign Function Interfaces\nVersion: 3.4.6\n"
            "Libs: -L${libdir} -lffi\nCflags: -I${includedir}\n"
        ),
        "sqlite3.pc": (
            "prefix=/usr\nexec_prefix=${prefix}\nlibdir=/lib\nincludedir=/usr/include\n\n"
            "Name: SQLite\nDescription: SQL database engine\nVersion: 3.54.1\n"
            "Libs: -L${libdir} -lsqlite3\nCflags: -I${includedir}\n"
        ),
        "pixman-1.pc": (
            "prefix=/usr\nexec_prefix=${prefix}\nlibdir=/lib\nincludedir=/usr/include\n\n"
            "Name: Pixman\nDescription: The pixman library\nVersion: 0.44.2\n"
            "Libs: -L${libdir} -lpixman-1\nCflags: -I${includedir}/pixman-1\n"
        ),
        "wayland-client.pc": (
            "prefix=/usr\nexec_prefix=${prefix}\nlibdir=/lib\nincludedir=/usr/include\n\n"
            "Name: Wayland Client\nDescription: Wayland client side library\nVersion: 1.26.0\n"
            "Requires.private: libffi\nLibs: -L${libdir} -lwayland-client\nCflags: -I${includedir}\n"
        ),
        "wayland-server.pc": (
            "prefix=/usr\nexec_prefix=${prefix}\nlibdir=/lib\nincludedir=/usr/include\n\n"
            "Name: Wayland Server\nDescription: Wayland server side library\nVersion: 1.26.0\n"
            "Requires.private: libffi\nLibs: -L${libdir} -lwayland-server\nCflags: -I${includedir}\n"
        ),
        "wayland-egl.pc": (
            "prefix=/usr\nexec_prefix=${prefix}\nlibdir=/lib\nincludedir=/usr/include\n\n"
            "Name: wayland-egl\nDescription: Frontend wayland-egl library\nVersion: 1.26.0\n"
            "Requires: wayland-client\nLibs: -L${libdir} -lwayland-egl\nCflags: -I${includedir}\n"
        ),
        "wayland-egl-backend.pc": (
            "prefix=/usr\nexec_prefix=${prefix}\nlibdir=/lib\nincludedir=/usr/include\n\n"
            "Name: wayland-egl-backend\nDescription: Backend wayland-egl interface\nVersion: 3\n"
            "Cflags: -I${includedir}\n"
        ),
        "xkbcommon.pc": (
            "prefix=/usr\nexec_prefix=${prefix}\nlibdir=/lib\nincludedir=/usr/include\n\n"
            "Name: xkbcommon\nDescription: XKB API common to servers and clients\nVersion: 1.7.0\n"
            "Libs: -L${libdir} -lxkbcommon\nCflags: -I${includedir}\n"
        ),
        "libcrypto.pc": (
            "prefix=/usr\nexec_prefix=${prefix}\nlibdir=/lib\nincludedir=/usr/include\n\n"
            "Name: LibreSSL-libcrypto\nDescription: LibreSSL cryptography library\nVersion: 4.4.1\n"
            "Libs: -L${libdir} -lcrypto\nCflags: -I${includedir}\n"
        ),
        "libssl.pc": (
            "prefix=/usr\nexec_prefix=${prefix}\nlibdir=/lib\nincludedir=/usr/include\n\n"
            "Name: LibreSSL-libssl\nDescription: Secure Sockets Layer and cryptography libraries\nVersion: 4.4.1\n"
            "Requires.private: libcrypto\nLibs: -L${libdir} -lssl\nCflags: -I${includedir}\n"
        ),
        "openssl.pc": (
            "prefix=/usr\nexec_prefix=${prefix}\nlibdir=/lib\nincludedir=/usr/include\n\n"
            "Name: LibreSSL\nDescription: Secure Sockets Layer and cryptography libraries and tools\nVersion: 4.4.1\n"
            "Requires: libssl libcrypto\n"
        ),
    }
    for name, body in pc_files.items():
        (pc_dir / name).write_text(body, encoding="utf-8")

    # 5. Bin wrappers
    clang_res = Path(subprocess.check_output(["/usr/bin/clang", "-print-resource-dir"], text=True).strip())
    clang_inc = clang_res / "include"

    # Minimal C++ runtime archive (operator new/delete, __dso_handle, __cxa_guard_*)
    _build_libcxx_min(sdk, usr_inc, cxx_inc, clang_inc, lib_dir, XPACK_BIN / "aarch64-none-elf-ar")

    silt_cc_script = f"""#!/usr/bin/env python3
import os
import shlex
import sys

SDK = {str(sdk)!r}
CLANG_INC = {str(clang_inc)!r}
args = sys.argv[1:]
scan_args = []
for _a in args:
    if _a.startswith("@") and os.path.isfile(_a[1:]):
        try:
            with open(_a[1:], "r", encoding="utf-8", errors="ignore") as _rf:
                scan_args.extend(shlex.split(_rf.read()))
        except OSError:
            scan_args.append(_a)
    else:
        scan_args.append(_a)

compile_only_flags = {{"-c", "-S", "-E", "-M", "-MM"}}
probe_flags = {{"--version", "-dumpmachine", "-dumpversion"}}

is_compile_only = any(a in compile_only_flags for a in scan_args)
has_inputs = any(
    a.endswith((".c", ".cc", ".cpp", ".cxx", ".S", ".s", ".o", ".a", ".so"))
    for a in scan_args
)
is_ld_probe = any(a in ("-Wl,--version", "-Wl,-v") for a in scan_args) and not has_inputs
is_probe = any(a in probe_flags or a.startswith("-print-") for a in scan_args)
if "-v" in scan_args and not has_inputs and not any(a.startswith("-Wl,") for a in scan_args):
    is_probe = True

base = [
    "/usr/bin/clang",
    "--target=aarch64-linux-musl",
    "-march=armv8-a",
    "-mno-outline-atomics",
    "-fPIC",
    "-nostdinc",
    "-isystem", f"{{SDK}}/usr/include",
    "-isystem", CLANG_INC,
]

if is_ld_probe:
    os.execv("/usr/bin/clang", ["/usr/bin/clang", "--target=aarch64-linux-musl", "-fuse-ld=lld"] + args)

if is_probe:
    os.execv("/usr/bin/clang", ["/usr/bin/clang", "--target=aarch64-linux-musl"] + args)

if is_compile_only:
    os.execv("/usr/bin/clang", base + args)

filtered = [a for a in args if a not in ("-no-pie", "-fno-pie")]
is_shared = "-shared" in scan_args
is_reloc = ("-r" in scan_args) or ("-Wl,-r" in scan_args)

link_common = [
    "-nostdlib",
    "-fuse-ld=lld",
    f"-L{{SDK}}/lib",
    f"-Wl,-rpath-link,{{SDK}}/lib",
    "-Wl,-z,relro",
    "-Wl,-z,now",
    "-Wl,-z,max-page-size=4096",
    "-Wl,-z,separate-code",
    "-Wl,--hash-style=both",
]

runtime_libs = [
    f"{{SDK}}/lib/libmusl_silt.so.1",
    f"{{SDK}}/lib/ld-silt.so.1",
    f"{{SDK}}/lib/libgcc.a",
    "-Wl,--exclude-libs,libgcc.a",
]

if is_reloc:
    cmd = base + ["-nostdlib", "-fuse-ld=lld"] + filtered
elif is_shared:
    cmd = base + link_common + filtered + runtime_libs
else:
    cmd = (
        base
        + link_common
        + [
            "-pie",
            "-Wl,-e,_start",
            "-Wl,--dynamic-linker=/lib/ld-silt.so.1",
            f"{{SDK}}/lib/musl_crt0.o",
            f"{{SDK}}/lib/silt_musl_start.o",
        ]
        + filtered
        + runtime_libs
    )

os.execv("/usr/bin/clang", cmd)
"""
    _write_exec(bin_dir / "silt-cc", silt_cc_script)

    silt_cxx_script = f"""#!/usr/bin/env python3
import os
import shlex
import sys

SDK = {str(sdk)!r}
CLANG_INC = {str(clang_inc)!r}
args = sys.argv[1:]
scan_args = []
for _a in args:
    if _a.startswith("@") and os.path.isfile(_a[1:]):
        try:
            with open(_a[1:], "r", encoding="utf-8", errors="ignore") as _rf:
                scan_args.extend(shlex.split(_rf.read()))
        except OSError:
            scan_args.append(_a)
    else:
        scan_args.append(_a)

compile_only_flags = {{"-c", "-S", "-E", "-M", "-MM"}}
probe_flags = {{"--version", "-dumpmachine", "-dumpversion"}}

is_compile_only = any(a in compile_only_flags for a in scan_args)
has_inputs = any(
    a.endswith((".c", ".cc", ".cpp", ".cxx", ".S", ".s", ".o", ".a", ".so"))
    for a in scan_args
)
is_ld_probe = any(a in ("-Wl,--version", "-Wl,-v") for a in scan_args) and not has_inputs
is_probe = any(a in probe_flags or a.startswith("-print-") for a in scan_args)
if "-v" in scan_args and not has_inputs and not any(a.startswith("-Wl,") for a in scan_args):
    is_probe = True

no_stdincxx = "-nostdinc++" in args
no_stdlibxx = "-nostdlib++" in args
has_libcxx = os.path.isdir(f"{{SDK}}/usr/include/c++/v1") and os.path.isfile(f"{{SDK}}/lib/libc++.so.1")
use_libcxx = has_libcxx and not no_stdincxx and not no_stdlibxx

if use_libcxx:
    cxx_flags = [
        "-nostdinc",
        "-nostdinc++",
        "-isystem", f"{{SDK}}/usr/include/c++/v1",
        "-isystem", f"{{SDK}}/usr/include",
        "-isystem", CLANG_INC,
    ]
elif no_stdincxx or no_stdlibxx:
    cxx_flags = [
        *([] if "-fexceptions" in scan_args else ["-fno-exceptions"]),
        "-nostdinc",
        "-nostdinc++",
        "-isystem", f"{{SDK}}/usr/include",
        "-isystem", CLANG_INC,
    ]
else:
    cxx_flags = [
        "-fno-exceptions",
        "-fno-rtti",
        "-nostdinc",
        "-nostdinc++",
        "-isystem", f"{{SDK}}/usr/include/c++/silt",
        "-isystem", f"{{SDK}}/usr/include",
        "-isystem", CLANG_INC,
    ]

base = [
    "/usr/bin/clang++",
    "--target=aarch64-linux-musl",
    "-march=armv8-a",
    "-mno-outline-atomics",
    "-fPIC",
    *cxx_flags,
]

if is_ld_probe:
    os.execv("/usr/bin/clang++", ["/usr/bin/clang++", "--target=aarch64-linux-musl", "-fuse-ld=lld"] + args)

if is_probe:
    os.execv("/usr/bin/clang++", ["/usr/bin/clang++", "--target=aarch64-linux-musl"] + args)

if is_compile_only:
    os.execv("/usr/bin/clang++", base + args)

strip_libs = {{"-no-pie", "-fno-pie", "-lstdc++", "-lc++", "-lc++abi", "-lgcc_s"}}
filtered = [a for a in args if a not in strip_libs]
scan_args_cxx = []
for _a in filtered:
    if _a.startswith("@") and os.path.isfile(_a[1:]):
        try:
            with open(_a[1:], "r", encoding="utf-8", errors="ignore") as _rf:
                scan_args_cxx.extend(__import__("shlex").split(_rf.read()))
        except OSError:
            scan_args_cxx.append(_a)
    else:
        scan_args_cxx.append(_a)
is_shared = "-shared" in scan_args_cxx
is_reloc = ("-r" in scan_args_cxx) or ("-Wl,-r" in scan_args_cxx)

link_common = [
    "-nostdlib",
    "-fuse-ld=lld",
    f"-L{{SDK}}/lib",
    f"-Wl,-rpath-link,{{SDK}}/lib",
    "-Wl,-z,relro",
    "-Wl,-z,now",
    "-Wl,-z,max-page-size=4096",
    "-Wl,-z,separate-code",
    "-Wl,--hash-style=both",
]

if use_libcxx:
    cxx_runtime = [f"{{SDK}}/lib/libc++.so.1"]
elif no_stdincxx or no_stdlibxx:
    cxx_runtime = []
else:
    cxx_runtime = [f"{{SDK}}/lib/libcxx_min.a", "-Wl,--exclude-libs,libcxx_min.a"]

runtime_libs = [
    *cxx_runtime,
    f"{{SDK}}/lib/libmusl_silt.so.1",
    f"{{SDK}}/lib/ld-silt.so.1",
    f"{{SDK}}/lib/libgcc.a",
    "-Wl,--exclude-libs,libgcc.a",
]

if is_reloc:
    cmd = base + ["-nostdlib", "-fuse-ld=lld"] + filtered
elif is_shared:
    cmd = base + link_common + filtered + runtime_libs
else:
    cmd = (
        base
        + link_common
        + [
            "-pie",
            "-Wl,-e,_start",
            "-Wl,--dynamic-linker=/lib/ld-silt.so.1",
            f"{{SDK}}/lib/musl_crt0.o",
            f"{{SDK}}/lib/silt_musl_start.o",
        ]
        + filtered
        + runtime_libs
    )

os.execv("/usr/bin/clang++", cmd)
"""
    _write_exec(bin_dir / "silt-c++", silt_cxx_script)

    for tool in ("ar", "ranlib", "strip", "nm", "objcopy", "readelf"):
        _symlink(str(XPACK_BIN / f"aarch64-none-elf-{tool}"), bin_dir / f"silt-{tool}")

    pkg_cfg_script = f"""#!/bin/sh
export PKG_CONFIG_DIR=""
export PKG_CONFIG_LIBDIR="{sdk}/lib/pkgconfig:{sdk}/usr/share/pkgconfig"
export PKG_CONFIG_SYSROOT_DIR="{sdk}"
exec /usr/bin/pkg-config "$@"
"""
    _write_exec(bin_dir / "silt-pkg-config", pkg_cfg_script)

    llvm_src_inc = silt_build / "ports-build" / "llvm" / "src" / "llvm" / "include"
    llvm_bld_inc = silt_build / "ports-build" / "llvm" / "build" / "target" / "include"
    llvm_bld_lib = silt_build / "ports-build" / "llvm" / "build" / "target" / "lib"
    has_cross_llvm = (
        (llvm_bld_lib / "libLLVM.so.21.1").is_file()
        and llvm_src_inc.is_dir()
        and llvm_bld_inc.is_dir()
    )
    if has_cross_llvm:
        if not (llvm_bld_lib / "libLLVM.so").exists():
            os.symlink("libLLVM.so.21.1", llvm_bld_lib / "libLLVM.so")
        llvm_cfg_script = f"""#!/usr/bin/env python3
import sys

INC_SRC = {str(llvm_src_inc)!r}
INC_BLD = {str(llvm_bld_inc)!r}
LIBDIR = {str(llvm_bld_lib)!r}
CPPFLAGS = f"-I{{INC_BLD}} -I{{INC_SRC}} -D_GNU_SOURCE -D__STDC_CONSTANT_MACROS -D__STDC_FORMAT_MACROS -D__STDC_LIMIT_MACROS"
COMPONENTS = "aarch64 aarch64asmparser aarch64codegen aarch64desc aarch64disassembler aarch64info aarch64utils aggressiveinstcombine analysis asmparser asmprinter bitreader bitwriter codegen core coroutines engine executionengine instcombine ipo irreader jitlink mc mcdisassembler mcjit mcparser native nativecodegen object orcjit orcshared orctargetprocess passes runtimedyld scalaropts selectiondag support target targetparser transformutils vectorize"

VALUES = {{
    "--version": "21.1.8",
    "--prefix": "/usr",
    "--includedir": INC_SRC,
    "--libdir": LIBDIR,
    "--cppflags": CPPFLAGS,
    "--cflags": CPPFLAGS,
    "--cxxflags": f"{{CPPFLAGS}} -std=c++17",
    "--ldflags": f"-L{{LIBDIR}}",
    "--libs": "-lLLVM",
    "--system-libs": "-lz -lm",
    "--shared-mode": "shared",
    "--has-rtti": "YES",
    "--build-mode": "Release",
    "--host-target": "aarch64-unknown-linux-musl",
    "--targets-built": "AArch64",
    "--components": COMPONENTS,
}}

out = []
saw_libs = False
for arg in sys.argv[1:]:
    if arg in ("--link-shared", "--link-static"):
        continue
    if arg in VALUES:
        out.append(VALUES[arg])
        if arg == "--libs":
            saw_libs = True
    elif not arg.startswith("-") and saw_libs:
        continue
    elif arg.startswith("--"):
        continue

print(" ".join(out))
"""
        _write_exec(bin_dir / "silt-llvm-config", llvm_cfg_script)

    host_gperf = shutil.which("gperf")
    if host_gperf:
        _symlink(host_gperf, bin_dir / "gperf")
    else:
        gperf_script = r'''#!/usr/bin/env python3
"""Minimal gperf-compatible lookup generator for Meson cross-builds (e.g. fontconfig)."""
import re
import sys

args = sys.argv[1:]
out_file = None
in_file = None
i = 0
while i < len(args):
    a = args[i]
    if a in ("--output-file", "-o") and i + 1 < len(args):
        out_file = args[i + 1]
        i += 2
    elif a.startswith("--output-file="):
        out_file = a.split("=", 1)[1]
        i += 1
    elif a in ("-L", "-m") and i + 1 < len(args):
        i += 2
    elif a.startswith("-"):
        i += 1
    else:
        in_file = a
        i += 1

text = open(in_file, "r", encoding="utf-8").read() if in_file else sys.stdin.read()
lines = text.splitlines()

hash_fn = "hash"
lookup_fn = "in_word_set"
pool_name = "stringpool"
struct_type = False
c_prolog = []
struct_lines = []
entries = []

in_c = False
in_struct = False
section = 0
for line in lines:
    s = line.strip()
    if s == "%%":
        section += 1
        continue
    if section == 0:
        if s == "%{":
            in_c = True
            continue
        if s == "%}":
            in_c = False
            continue
        if in_c:
            c_prolog.append(line)
            continue
        if s.startswith("%struct-type"):
            struct_type = True
            continue
        if s.startswith("%define hash-function-name"):
            hash_fn = s.split()[-1]
            continue
        if s.startswith("%define lookup-function-name"):
            lookup_fn = s.split()[-1]
            continue
        if s.startswith("%define string-pool-name"):
            pool_name = s.split()[-1]
            continue
        if s.startswith("%"):
            continue
        if s.startswith("struct "):
            in_struct = True
        if in_struct:
            struct_lines.append(line)
            if "};" in s:
                in_struct = False
    elif section == 1:
        if not s or s.startswith("#") or s.startswith("/*"):
            continue
        if "," in s:
            k, v = s.split(",", 1)
            k = k.strip()
            v = v.strip()
            if k.startswith('"') and k.endswith('"'):
                k = k[1:-1]
            entries.append((k, v))
        else:
            entries.append((s, None))

out = ["#include <stddef.h>", "#include <string.h>"]
if c_prolog:
    out.extend(c_prolog)

if struct_type and struct_lines:
    out.extend(struct_lines)
    m_st = re.search(r"struct\s+([A-Za-z_][A-Za-z0-9_]*)", "\n".join(struct_lines))
    st_name = m_st.group(1) if m_st else "WordEntry"
    pool_bytes = []
    offsets = []
    off = 0
    for k, _ in entries:
        offsets.append(off)
        b = k.encode("utf-8") + b"\x00"
        pool_bytes.append(b)
        off += len(b)
    raw = b"".join(pool_bytes)
    hex_bytes = ", ".join(f"0x{x:02x}" for x in raw) if raw else "0"
    out.append(f"static const char {pool_name}[] = {{ {hex_bytes} }};")
    out.append(f"static const struct {st_name} wordlist[] = {{")
    for idx, (k, v) in enumerate(entries):
        val = v if v is not None else "0"
        out.append(f"  {{ {offsets[idx]}, {val} }},")
    out.append("};")
    out.append(f"static unsigned int __attribute__((unused)) {hash_fn}(register const char *str, register size_t len) {{")
    out.append("  unsigned int h = 5381U;")
    out.append("  for (size_t i = 0; i < len; i++) h = ((h << 5) + h) + (unsigned char)str[i];")
    out.append("  return h;")
    out.append("}")
    out.append(f"static const struct {st_name} *{lookup_fn}(register const char *str, register size_t len) {{")
    out.append("  for (size_t i = 0; i < sizeof(wordlist) / sizeof(wordlist[0]); i++) {")
    out.append(f"    const char *w = {pool_name} + wordlist[i].name;")
    out.append("    if (strlen(w) == len && memcmp(str, w, len) == 0) return &wordlist[i];")
    out.append("  }")
    out.append("  return NULL;")
    out.append("}")
else:
    out.append("static const char * const wordlist[] = {")
    for k, _ in entries:
        esc = k.replace('"', '\\"')
        out.append(f'  "{esc}",')
    out.append("};")
    out.append(f"const char *{lookup_fn}(const char *str, size_t len) {{")
    out.append("  for (size_t i = 0; i < sizeof(wordlist) / sizeof(wordlist[0]); i++) {")
    out.append("    if (strlen(wordlist[i]) == len && memcmp(str, wordlist[i], len) == 0) return wordlist[i];")
    out.append("  }")
    out.append("  return NULL;")
    out.append("}")

result = "\n".join(out) + "\n"
if out_file:
    open(out_file, "w", encoding="utf-8").write(result)
else:
    sys.stdout.write(result)
'''
        _write_exec(bin_dir / "gperf", gperf_script)

    # VESA CVT 1.2 modeline generator (used by Mutter's gen-default-modes.py)
    cvt_script = r'''#!/usr/bin/env python3
import math
import sys

def calc_cvt(h_pixels: int, v_lines: int, refresh: float = 60.0) -> tuple[float, int, int, int, int, int, int, int, int]:
    CELL_GRAN = 8
    MIN_PORCH = 3
    MIN_V_BPORCH = 6
    MIN_VSYNC_BP = 550.0
    CLOCK_STEP = 0.25
    HSYNC_PERCENT = 8.0
    C_PRIME = 30.0
    M_PRIME = 300.0

    h_pixels_rnd = (h_pixels // CELL_GRAN) * CELL_GRAN
    v_lines_rnd = v_lines
    aspect = h_pixels_rnd / float(v_lines_rnd)
    if abs(aspect - 4.0 / 3.0) < 0.05:
        v_sync_rnd = 4
    elif abs(aspect - 16.0 / 9.0) < 0.05:
        v_sync_rnd = 5
    elif abs(aspect - 16.0 / 10.0) < 0.05:
        v_sync_rnd = 6
    elif abs(aspect - 5.0 / 4.0) < 0.05 or abs(aspect - 15.0 / 9.0) < 0.05:
        v_sync_rnd = 7
    else:
        v_sync_rnd = 10

    h_period_est = ((1.0 / refresh) - (MIN_VSYNC_BP / 1000000.0)) / (v_lines_rnd + MIN_PORCH) * 1000000.0
    v_sync_bp = int(math.floor(MIN_VSYNC_BP / h_period_est)) + 1
    if v_sync_bp < (v_sync_rnd + MIN_V_BPORCH):
        v_sync_bp = v_sync_rnd + MIN_V_BPORCH
    v_bporch = v_sync_bp - v_sync_rnd
    total_v_lines = v_lines_rnd + v_sync_bp + MIN_PORCH

    ideal_duty_cycle = C_PRIME - (M_PRIME * h_period_est / 1000.0)
    if ideal_duty_cycle < 20.0:
        ideal_duty_cycle = 20.0
    h_blank = int(math.floor(h_pixels_rnd * ideal_duty_cycle / (100.0 - ideal_duty_cycle) / (2.0 * CELL_GRAN))) * (2 * CELL_GRAN)
    total_pixels = h_pixels_rnd + h_blank

    act_pixel_freq = CLOCK_STEP * math.floor((total_pixels / h_period_est) / CLOCK_STEP)
    h_sync_w = int(math.floor(total_pixels * HSYNC_PERCENT / 100.0 / CELL_GRAN)) * CELL_GRAN
    h_sync_start = h_pixels_rnd + (h_blank // 2) - h_sync_w
    h_sync_end = h_sync_start + h_sync_w
    v_sync_start = v_lines_rnd + MIN_PORCH
    v_sync_end = v_sync_start + v_sync_rnd
    return (act_pixel_freq, h_pixels_rnd, h_sync_start, h_sync_end, total_pixels, v_lines_rnd, v_sync_start, v_sync_end, total_v_lines)

def main() -> int:
    args = [a for a in sys.argv[1:] if not a.startswith("-")]
    if len(args) < 2:
        return 1
    h = int(args[0])
    v = int(args[1])
    r = float(args[2]) if len(args) >= 3 else 60.0
    pclk, hd, hss, hse, ht, vd, vss, vse, vt = calc_cvt(h, v, r)
    hsync_khz = (pclk * 1000.0) / ht
    vfreq = (pclk * 1000000.0) / (ht * vt)
    m_hz = (pclk * 1000000.0) / (ht * vt)
    print(f"# {hd}x{vd} {vfreq:.2f} Hz (CVT {hd*vd/1000000.0:.2f}M) hsync: {hsync_khz:.2f} kHz; pclk: {pclk:.2f} MHz")
    print(f'Modeline "{hd}x{vd}_{r:.2f}"  {pclk:.2f}  {hd} {hss} {hse} {ht}  {vd} {vss} {vse} {vt} -hsync +vsync')
    return 0

if __name__ == "__main__":
    raise SystemExit(main())
'''
    _write_exec(bin_dir / "cvt", cvt_script)

    # 6. CMake toolchain & Meson cross file
    toolchain_cmake = f"""set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

set(CMAKE_C_COMPILER "{bin_dir / 'silt-cc'}")
set(CMAKE_CXX_COMPILER "{bin_dir / 'silt-c++'}")
set(CMAKE_AR "{bin_dir / 'silt-ar'}" CACHE FILEPATH "Archiver")
set(CMAKE_RANLIB "{bin_dir / 'silt-ranlib'}" CACHE FILEPATH "Ranlib")
set(CMAKE_STRIP "{bin_dir / 'silt-strip'}" CACHE FILEPATH "Strip")

set(CMAKE_SYSROOT "{sdk}")
set(CMAKE_FIND_ROOT_PATH "{sdk}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)

set(PKG_CONFIG_EXECUTABLE "{bin_dir / 'silt-pkg-config'}" CACHE FILEPATH "pkg-config")

set(CMAKE_INSTALL_PREFIX "/usr" CACHE PATH "Install prefix")
set(CMAKE_INSTALL_LIBDIR "lib" CACHE PATH "Library dir")
set(CMAKE_INSTALL_BINDIR "bin" CACHE PATH "Binary dir")
set(CMAKE_INSTALL_DATADIR "share" CACHE PATH "Data dir")
set(CMAKE_INSTALL_SYSCONFDIR "/etc/conf.d" CACHE PATH "Sysconf dir")
"""
    (sdk / "toolchain.cmake").write_text(toolchain_cmake, encoding="utf-8")

    _stage_pylib(silt_source, sdk)
    _stage_sassc(silt_source, silt_build, bin_dir)

    host_tools = []
    for tool_name in (
        "glib-mkenums",
        "glib-genmarshal",
        "glib-compile-resources",
        "glib-compile-schemas",
        "gdbus-codegen",
        "wayland-scanner",
        "gtk4-update-icon-cache",
    ):
        found = shutil.which(tool_name)
        if found:
            host_tools.append(f"{tool_name} = '{found}'")
    host_tools.append(f"sassc = '{bin_dir / 'sassc'}'")
    host_tools.append(f"cvt = '{bin_dir / 'cvt'}'")
    if has_cross_llvm:
        host_tools.append(f"llvm-config = '{bin_dir / 'silt-llvm-config'}'")
    extra_bins = ("\n" + "\n".join(host_tools)) if host_tools else ""

    meson_cross = f"""[binaries]
c = '{bin_dir / 'silt-cc'}'
cpp = '{bin_dir / 'silt-c++'}'
ar = '{bin_dir / 'silt-ar'}'
strip = '{bin_dir / 'silt-strip'}'
pkg-config = '{bin_dir / 'silt-pkg-config'}'
pkgconfig = '{bin_dir / 'silt-pkg-config'}'{extra_bins}

[host_machine]
system = 'linux'
cpu_family = 'aarch64'
cpu = 'cortex-a72'
endian = 'little'

[properties]
sys_root = '{sdk}'
pkg_config_libdir = '{sdk}/lib/pkgconfig:{sdk}/usr/share/pkgconfig'
growing_stack = false
have_c99_vsnprintf = true
have_c99_snprintf = true
have_unix98_printf = true
sqlite3_has_fts5 = 'true'
"""
    (sdk / "meson-cross.ini").write_text(meson_cross, encoding="utf-8")

    return sdk


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--silt-source", type=Path, default=Path(__file__).resolve().parent.parent)
    ap.add_argument("--silt-build", type=Path, default=None)
    args = ap.parse_args()
    silt_build = args.silt_build or (args.silt_source / "build")
    sdk = stage_sdk(args.silt_source, silt_build)
    print(f"Staged Silt SDK at {sdk}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
