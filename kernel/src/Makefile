# Makefile for NoMount

ifeq ($(filter /%,$(src)),)
NM_REAL_PATH := $(realpath $(srctree)/$(src))
else
NM_REAL_PATH := $(realpath $(src))
endif

NOMOUNT_COMMITS := $(shell \
    git -C '$(NM_REAL_PATH)' remote get-url origin 2>/dev/null | grep -qi 'nomount' && \
    git -C '$(NM_REAL_PATH)' rev-list --count HEAD 2>/dev/null)

ifneq ($(NOMOUNT_COMMITS),)
ccflags-y += -DNOMOUNT_COMMIT_COUNT=\"$(NOMOUNT_COMMITS)\"
endif

obj-$(CONFIG_NOMOUNT) += nomount.o
ccflags-y += -std=gnu11 -Wno-declaration-after-statement -O3 -fno-stack-protector

ifeq ($(shell grep -qE '\(\*[[:space:]]*__get\)' $(srctree)/include/linux/xattr.h 2>/dev/null && echo 1 || echo 0),1)
ccflags-y += -DNM_HAS_XATTR__GET
endif

# Older kernels may backport the four-argument statx/getattr API.
ifeq ($(shell grep -qE 'vfs_getattr_nosec([^;]*,){3}' $(srctree)/include/linux/fs.h 2>/dev/null && echo 1 || echo 0),1)
ccflags-y += -DNM_HAS_GETATTR_REQUEST_MASK
endif

# Some downstream kernels remove ->iterate from file_operations while
# keeping an older LINUX_VERSION_CODE. Detect the field signature directly.
NM_FS_H := $(srctree)/include/linux/fs.h
ifneq ($(wildcard $(NM_FS_H)),)
ifeq ($(shell grep -qE '\(\*[[:space:]]*iterate\)[[:space:]]*\([^;]*dir_context[^;]*\)' $(NM_FS_H) 2>/dev/null && echo 1 || echo 0),1)
ccflags-y += -DNM_HAS_ITERATE=1
else
ccflags-y += -DNM_HAS_ITERATE=0
endif
endif
