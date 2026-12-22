/* VGEmu/Moonreel: build configuration for the vendored libopus decoder subset.
 * Upstream libopus 1.3.1 (BSD-3-Clause, see COPYING) normally generates this file via autotools.
 * Fixed-point build, C99 variable-size arrays (no alloca), float API disabled. */
#ifndef VGEMU_OPUS_CONFIG_H
#define VGEMU_OPUS_CONFIG_H

#define OPUS_BUILD 1
#define PACKAGE_VERSION "1.3.1"

#define HAVE_STDINT_H 1
#define HAVE_STDLIB_H 1
#define HAVE_STRING_H 1
#define HAVE_MEMORY_H 1

#define VAR_ARRAYS 1
#define FIXED_POINT 1
#define DISABLE_FLOAT_API 1
#define DISABLE_UPDATE_DRAFT 1

#endif
