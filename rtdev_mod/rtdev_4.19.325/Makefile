obj-m := qspd_core.o

# Clang 14+ on arm64 may emit outline-atomic libcalls (__aarch64_ldadd4_*),
# which do not exist in a 4.19 non-GKI kernel. No-op on GCC / older clang.
ccflags-y += $(call cc-option,-mno-outline-atomics,)
