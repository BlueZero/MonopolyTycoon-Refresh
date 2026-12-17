/* glibc's features.h normally selects a list of missing libc functions
 * from a target-specific installed runtime. There is no guest libc here:
 * link.py enumerates imports and the native linker requires every gate. */
#if !defined(REFRESH_GUEST) || !defined(__i386__) || __STDC_HOSTED__
#error This include directory is only for the freestanding i386 adapter
#endif
