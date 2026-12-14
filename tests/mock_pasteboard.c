/* Test double for pasteboard.h. Never touches the system clipboard. */
#include "pasteboard.h"

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

/*
 * The sanitizer runtime can reuse a descriptor closed before exec.
 * Close it after runtime initialization, just before main() starts.
 */
__attribute__((constructor)) static void close_test_stream(void) {
    const char *stream = getenv("EZCLIP_TEST_CLOSE");
    if (!stream) {
        return;
    }
    if ((*stream != '1' && *stream != '2') || stream[1] || close(*stream - '0')) {
        abort();
    }
}

int pasteboard_copy(const char *text, size_t len) {
    if (getenv("COPY_FAIL")) {
        return -1;
    }
    if (getenv("COPY_SLOW")) {
        usleep(12000);
    }
    FILE *out = fopen("test.clip", "wb");
    if (!out) {
        return -1;
    }
    size_t written = fwrite(text, 1, len, out);
    return fclose(out) || written != len;
}

char *pasteboard_capture(size_t *len) {
    (void)len;
    abort(); /* Only the isolated native test exercises capture. */
}
