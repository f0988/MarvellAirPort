/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * kmod_info: the one module symbol every kext must export.
 *
 * kmutil refuses to place a kext into a kernel collection without it:
 *
 *   KMErrorDomain Code=31 ... cannot be placed in kernel collection because:
 *   kexts must have a _kmod_info symbol
 *
 * An IOKit driver is matched through IOKitPersonalities, not through a module
 * entry point, so nothing in MarvellAirPort.cpp declares this and the link
 * still succeeds without it -- the omission only shows up at load time.
 * Xcode's kernel-extension target generates exactly this file; a hand-rolled
 * build has to ship it (see docs/GETTING-STARTED.zh-CN.md section 7.5.2).
 *
 * KMOD_EXPLICIT_DECL stringifies its first argument into kmod_info.name, so
 * the bundle identifier is written as a token rather than as a string here.
 */
#include <mach/mach_types.h>

/* build-kext.sh passes the CFBundleVersion from Info.plist; the fallback only
 * exists so the file can be read on its own.  A mismatch would make
 * 'kmutil showloaded' print a module version the bundle does not claim. */
#ifndef MV_KEXT_VERSION
#define MV_KEXT_VERSION "0.7.0"
#endif

/* _start/_stop come from libkmod and forward to _realmain/_antimain, which an
 * IOKit kext leaves null: its entry point is the class, not a kmod function.
 * Without libkmod in the SDK the link uses null entry points instead, which is
 * equivalent for a kext of this kind. */
#ifndef MV_KMOD_NO_LIBKMOD
extern kern_return_t _start(kmod_info_t * ki, void * data);
extern kern_return_t _stop(kmod_info_t * ki, void * data);
#define MV_KMOD_START _start
#define MV_KMOD_STOP _stop
#else
#define MV_KMOD_START ((kmod_start_func_t *)0)
#define MV_KMOD_STOP ((kmod_stop_func_t *)0)
#endif

/* Xcode's clang defines __APPLE_CC__; a Homebrew clang does not.  The value is
 * only a build-tool marker the loader stores, so zero is a safe stand-in. */
#ifndef __APPLE_CC__
#define __APPLE_CC__ 0
#endif

__attribute__((visibility("default")))
KMOD_EXPLICIT_DECL(org.marvellw8897.MarvellAirPort, MV_KEXT_VERSION, MV_KMOD_START, MV_KMOD_STOP)

__private_extern__ kmod_start_func_t * _realmain = 0;
__private_extern__ kmod_stop_func_t * _antimain = 0;
__private_extern__ int _kext_apple_cc = __APPLE_CC__;
