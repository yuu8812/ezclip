#ifndef EZCLIP_PASTEBOARD_H
#define EZCLIP_PASTEBOARD_H

#include <stddef.h>

/* Publish exact UTF-8 bytes to the pasteboard. Returns 0 on success. */
int pasteboard_copy(const char *text, size_t len);

/* Explicit one-shot read. Caller owns the returned buffer. */
char *pasteboard_capture(size_t *len);

#endif /* EZCLIP_PASTEBOARD_H */
