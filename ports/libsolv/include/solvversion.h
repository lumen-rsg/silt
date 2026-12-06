#ifndef LIBSOLV_SOLVVERSION_H
#define LIBSOLV_SOLVVERSION_H

#define LIBSOLV_VERSION_STRING "0.7.41"
#define LIBSOLV_VERSION_MAJOR 0
#define LIBSOLV_VERSION_MINOR 7
#define LIBSOLV_VERSION_PATCH 41
#define LIBSOLV_VERSION (LIBSOLV_VERSION_MAJOR * 10000 + LIBSOLV_VERSION_MINOR * 100 + LIBSOLV_VERSION_PATCH)

extern const char solv_version[];
extern int solv_version_major;
extern int solv_version_minor;
extern int solv_version_patch;
extern const char solv_toolversion[];

#define LIBSOLV_FEATURE_LINKED_PKGS 1
#define LIBSOLV_FEATURE_COMPLEX_DEPS 1
#define LIBSOLV_FEATURE_MULTI_SEMANTICS 1

#define LIBSOLV_TOOLVERSION "1.2"

#endif
