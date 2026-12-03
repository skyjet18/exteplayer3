#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "debug.h"

/* -L LOG_TIME and the ring of the last lines (tools/debug.c). */

static char *read_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    static char buf[200 * 300];
    size_t n;

    assert(f);
    n = fread(buf, 1, sizeof(buf) - 1, f);
    buf[n] = '\0';
    fclose(f);
    return buf;
}

static int is_digits(const char *s, int n)
{
    int i;
    for (i = 0; i < n; i++)
        if (s[i] < '0' || s[i] > '9')
            return 0;
    return 1;
}

int main(void)
{
    char path[] = "log_ring_test_XXXXXX";
    const char *p;
    char *text;
    int silent = 1, level = 0, i, fd;

    /* the time prefix: none, local time, seconds since the start */
    LOG_TIME = 0;
    assert(!strcmp(log_time_prefix(), ""));
    LOG_TIME = 1;
    p = log_time_prefix();
    assert(strlen(p) == 13 && p[2] == ':' && p[5] == ':' && p[8] == '.' && p[12] == ' ');
    assert(is_digits(p, 2) && is_digits(p + 3, 2) && is_digits(p + 6, 2) && is_digits(p + 9, 3));
    LOG_TIME = 2;
    p = log_time_prefix();
    assert(p[0] == '[' && strstr(p, "] ") && strchr(p, '.'));
    LOG_TIME = 0;

    fd = mkstemp(path);
    assert(fd >= 0);
    close(fd);
    log_ring_set_path(path);

    /* a silent error line and a debug line that is off: only the error is kept */
    log_error(&silent, "silent error %d\n", 5);
    log_printf(&level, 10, "debug line that is off\n");
    log_ring_dump("test");
    text = read_file(path);
    assert(strstr(text, "exteplayer3: the last 1 lines, test\n"));
    assert(strstr(text, "silent error 5"));
    assert(strstr(text, "log_ring_test.c:main"));
    assert(!strstr(text, "debug line that is off"));

    /* more lines than the ring holds: the last 200 */
    for (i = 0; i < 250; i++)
        log_ring_add("line %d\n", i);
    log_ring_dump("full");
    text = read_file(path);
    assert(strstr(text, "the last 200 lines, full"));
    assert(strstr(text, "line 249\n") && strstr(text, "line 50\n"));
    assert(!strstr(text, "line 49\n") && !strstr(text, "silent error"));

    unlink(path);
    printf("log ring: ok\n");
    return 0;
}
