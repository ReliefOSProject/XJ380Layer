# SPDX-License-Identifier: Apache-2.0
# Use the upstream directory build and dependency engine with POSIX C headers.
override c_flags = -MMD -MF $(depfile) $(cppflags-y) $(KBUILD_CPPFLAGS) $(_c_flags) $(basename_flags)
.SHELLFLAGS := -ec
