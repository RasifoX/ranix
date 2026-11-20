/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef TYPES_H
#define TYPES_H
typedef unsigned char uint8_t;
typedef unsigned short uint16_t;
typedef unsigned int uint32_t;
typedef unsigned long long uint64_t;
typedef signed char int8_t;
typedef signed short int16_t;
typedef signed int int32_t;
typedef signed long long int64_t;
/* the compiler's own widths for the target: a size and a pointer as an integer
 * are 32 bits on a 32-bit CPU */
typedef __SIZE_TYPE__    size_t;
typedef __UINTPTR_TYPE__ uintptr_t;

typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t   s8;
typedef int16_t  s16;
typedef int32_t  s32;
typedef int64_t  s64;

typedef __PTRDIFF_TYPE__ ssize_t;
typedef long long     off_t;        /* file offsets are 64-bit on every CPU (Linux loff_t) */
typedef int           pid_t;
typedef unsigned int  mode_t;
typedef unsigned int  dev_t;
typedef unsigned int  uid_t;
typedef unsigned int  gid_t;

#define NULL ((void *)0)
#endif
