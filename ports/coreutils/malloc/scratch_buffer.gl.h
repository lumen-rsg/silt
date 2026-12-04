#pragma once

#ifndef libc_hidden_proto
#define libc_hidden_proto(name)
#endif
#ifndef libc_hidden_def
#define libc_hidden_def(name)
#endif
#ifndef __glibc_likely
#define __glibc_likely(cond) __builtin_expect(!!(cond), 1)
#endif
#ifndef __glibc_unlikely
#define __glibc_unlikely(cond) __builtin_expect(!!(cond), 0)
#endif

#include "../../vendor/coreutils-9.11/lib/malloc/scratch_buffer.h"
