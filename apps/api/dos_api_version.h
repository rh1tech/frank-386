#ifndef __NATIVE_DOS_API_VERSION_H__
#define __NATIVE_DOS_API_VERSION_H__

#define DOS_API_VERSION (28)

/* Native compatibility blocks (Frank Dev and PicoMite). The application
 * requests this stack through the existing native process requirements. */
#define DOS_COMPAT_API_VERSION 26u
#define DOS_COMPAT_STACK_SIZE (64u * 1024u)

#endif /* __NATIVE_DOS_API_VERSION_H__ */
