// VGEmu core — 64 位文件偏移 seek/tell 兼容层（大文件 >2GiB 支持）
//   Windows (MSVC/MinGW)：_fseeki64 / _ftelli64（long 只有 32 位，fseek/ftell 超 2GiB 溢出）
//   POSIX / iOS / Clang：fseeko / ftello（off_t；32 位平台需 -D_FILE_OFFSET_BITS=64）
// 用法：#include "vgemu/io64.h"，把 fseek(fp, (long)off, SEEK_SET) 换 vgemu::fseek64(fp, (int64_t)off, SEEK_SET)，
//       long sz = ftell(fp) 换 int64_t sz = vgemu::ftell64(fp)。
#pragma once

#include <cstdint>
#include <cstdio>

#ifndef _WIN32
#include <sys/types.h>
#endif

namespace vgemu {

#ifdef _WIN32
inline int fseek64(std::FILE* f, int64_t off, int origin) { return _fseeki64(f, (long long)off, origin); }
inline int64_t ftell64(std::FILE* f) { return (int64_t)_ftelli64(f); }
#else
inline int fseek64(std::FILE* f, int64_t off, int origin) { return ::fseeko(f, (off_t)off, origin); }
inline int64_t ftell64(std::FILE* f) { return (int64_t)::ftello(f); }
#endif

#define VG_FSEEK64(fp, off, origin) ::vgemu::fseek64((fp), (int64_t)(off), (origin))
#define VG_FTELL64(fp) ::vgemu::ftell64((fp))

}  // namespace vgemu
