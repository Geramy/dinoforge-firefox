#
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at http://mozilla.org/MPL/2.0/.
#
# DinoForgeOS coreconf platform rules (aarch64-unknown-dinoforge & x86_64-unknown-dinoforge)

CC     ?= clang
CCC    ?= clang++
RANLIB ?= llvm-ranlib
LD     ?= ld.lld

include $(CORE_DEPTH)/coreconf/UNIX.mk

USE_PTHREADS = 1
IMPL_STRATEGY = _PTH
USE_64 = 1
CROSS_COMPILE = 1
DEFAULT_COMPILER = clang
CC_IS_CLANG = 1
NS_USE_GCC = 1

DEFINES += -DDINOFORGE -D__dinoforge__ -D__DINOFORGE_OS__ -D_GNU_SOURCE -D_REENTRANT
DEFINES += -DNO_SYSINFO -DNO_FORK_CHECK -DSEED_ONLY_DEV_URANDOM -DNSS_NO_INIT_SUPPORT
DEFINES += -DHAVE_STRERROR -DHAVE_UNISTD_H -DHAVE_BSD_FLOCK

ifeq ($(OS_TEST),aarch64)
	CPU_ARCH = aarch64
	ARCHFLAG ?= -march=armv8-a -ftls-model=initial-exec
else ifeq ($(OS_TEST),x86_64)
	CPU_ARCH = x86_64
	ARCHFLAG ?= -march=x86-64-v2 -ftls-model=initial-exec
else
	CPU_ARCH = $(OS_TEST)
	ARCHFLAG ?= -ftls-model=initial-exec
endif

ifdef BUILD_OPT
ifeq (11,$(ALLOW_OPT_CODE_SIZE)$(OPT_CODE_SIZE))
	OPTIMIZER = -Os
else
	OPTIMIZER = -O2
endif
endif

ifndef COMPILER_TAG
COMPILER_TAG := _clang
endif

LIBC_TAG = _musl
CPU_TAG = _$(CPU_ARCH)

# Build single unified libfreebl3.so (linking libnssutil3.so + libnspr4.so directly)
FREEBL_NO_DEPEND =
FREEBL_LOWHASH =

# Use NSS vendored zlib and sqlite3 (not host system libraries)
USE_SYSTEM_ZLIB =
NSS_USE_SYSTEM_SQLITE =

ifndef INTERNAL_TOOLS
# Sysroot must be provided by build script via DINOFORGE_SYSROOT_LIB / DINOFORGE_SYSROOT_INC
DINOFORGE_SYSROOT_LIB ?= $(CORE_DEPTH)/../../runtime/sdk/sysroot/$(CPU_ARCH)/lib
DINOFORGE_SYSROOT_INC ?= $(CORE_DEPTH)/../../runtime/sdk/sysroot/$(CPU_ARCH)/include

OS_CFLAGS = $(DSO_CFLAGS) $(ARCHFLAG) -U__linux__ -U__linux -Ulinux -ffunction-sections -fdata-sections -DHAVE_STRERROR -nostdinc -isystem $(DINOFORGE_SYSROOT_INC) $(if $(DINOFORGE_CLANG_INC),-isystem $(DINOFORGE_CLANG_INC))
DSO_CFLAGS = -fPIC

# Runtime deps for DinoForgeOS DSOs (ld-dino.so + musl libc.so + compiler-rt builtins)
DINOFORGE_RUNTIME_LIBS = $(DINOFORGE_SYSROOT_LIB)/libc.so $(DINOFORGE_SYSROOT_LIB)/ld-dino.so $(DINOFORGE_SYSROOT_LIB)/libclang_rt.builtins.a

OS_PTHREAD =
OS_LIBS = $(DINOFORGE_RUNTIME_LIBS)

DSO_LDOPTS = -nostdlib -shared $(ARCHFLAG) -Wl,--gc-sections -Wl,--hash-style=gnu -Wl,--pack-dyn-relocs=relr -Wl,-z,relro -Wl,-z,now -Wl,-z,noexecstack -Wl,-z,max-page-size=4096 -Wl,-rpath,/lib
ZDEFS_FLAG = -Wl,-z,defs
DSO_LDOPTS += $(ZDEFS_FLAG)

LDFLAGS += $(ARCHFLAG) -Wl,-z,noexecstack
else
OS_CFLAGS = -O2
OS_LIBS =
LDFLAGS =
endif

MKSHLIB = $(CC) $(DSO_LDOPTS) -Wl,-soname -Wl,$(@:$(OBJDIR)/%.so=%.so)

ifdef MAPFILE
	MKSHLIB += -Wl,--version-script,$(MAPFILE)
endif
PROCESS_MAP_FILE = grep -v ';-' $< | \
	sed -e 's,;+,,' -e 's; DATA ;;' -e 's,;;,,' -e 's,;.*,;,' > $@
