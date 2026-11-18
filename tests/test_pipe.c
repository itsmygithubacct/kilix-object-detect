/*
 * The pipe on its own, and the two doors opened for siblings.
 *
 * A face detector and a face embedder both live behind kod_pipe; what
 * they need proven here is that a reply comes back whole, that a missing
 * tool never opens, that the deadline is on the whole read, and that a
 * class outside COCO's allowlist can be let through on request.
 */

#include "kilix_object_detect.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <signal.h>
#include <unistd.h>
#include <sys/wait.h>

#define CHECK(condition)                                                      \
    do {                                                                      \
        if (!(condition)) {                                                   \
            (void)fprintf(stderr, "%s:%d: check failed: %s\n",                \
                          __FILE__, __LINE__, #condition);                    \
            return false;                                                     \
        }                                                                     \
    } while (false)

static const char *const FAKE[] = {"python3", "tests/fake_detect.py", NULL};
static const char *const GEOMETRY[] = {"--geometry", "64x64", NULL};

static long elapsed_ms_since(const struct timespec *from)
{
    struct timespec now;

    (void)clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - from->tv_sec) * 1000 +
           (now.tv_nsec - from->tv_nsec) / 1000000;
}

static bool test_a_reply_comes_back_whole(void)
{
    kod_pipe *pipe = NULL;
    kod_pipe_options options;
    uint8_t request[64 * 64 * 4];
    uint8_t reply[KOD_REPLY_BYTES];
    float rows[KOD_REPLY_ROWS][KOD_REPLY_COLUMNS];

    kod_pipe_options_init(&options);
    options.argv = FAKE;
    options.extra = GEOMETRY;
    options.timeout_seconds = 10;
    CHECK(kod_pipe_open(&pipe, &options));
    CHECK(!kod_pipe_warm(pipe));
    (void)memset(request, 0x40, sizeof(request));
    CHECK(kod_pipe_call(pipe, request, sizeof(request), reply, sizeof(reply)));
    CHECK(kod_pipe_warm(pipe));
    CHECK(kod_pipe_error(pipe) == NULL);
    (void)memcpy(rows, reply, sizeof(rows));
    CHECK(rows[0][0] == 0.0f);
    CHECK(rows[0][1] > 0.89f && rows[0][1] < 0.91f);
    /* A second round, so the steady-state clock is exercised too. */
    CHECK(kod_pipe_send(pipe, request, sizeof(request)));
    CHECK(kod_pipe_receive(pipe, reply, sizeof(reply)));
    kod_pipe_close(pipe);
    return true;
}

static bool test_a_missing_tool_never_opens(void)
{
    static const char *const MISSING[] = {"./definitely-not-a-tool", NULL};
    kod_pipe *pipe = NULL;
    kod_pipe_options options;

    kod_pipe_options_init(&options);
    options.argv = MISSING;
    options.log_path = "/dev/null";
    CHECK(!kod_pipe_open(&pipe, &options));
    CHECK(pipe == NULL);
    CHECK(!kod_pipe_open(&pipe, NULL));
    options.argv = NULL;
    CHECK(!kod_pipe_open(&pipe, &options));
    return true;
}

static bool test_resolution(void)
{
    char storage[512];
    const char *argv[KOD_ARGV_MAX + 1];

    (void)unsetenv("KOD_TEST_PIPE");
    CHECK(kod_pipe_resolve("KOD_TEST_PIPE", "kilix-look-detect", storage,
                           sizeof(storage), argv, KOD_ARGV_MAX + 1u));
    CHECK(argv[1] == NULL);
    CHECK(strstr(argv[0], "kilix-look-detect") != NULL);

    CHECK(setenv("KOD_TEST_PIPE", "  python3   tests/fake_detect.py ", 1) == 0);
    CHECK(kod_pipe_resolve("KOD_TEST_PIPE", "kilix-look-detect", storage,
                           sizeof(storage), argv, KOD_ARGV_MAX + 1u));
    CHECK(strcmp(argv[0], "python3") == 0);
    CHECK(strcmp(argv[1], "tests/fake_detect.py") == 0);
    CHECK(argv[2] == NULL);

    /* Too many words is refused whole and the bundled tool stands in;
     * never a truncated command. */
    CHECK(setenv("KOD_TEST_PIPE", "a b c d e f g h i j k l m n o", 1) == 0);
    CHECK(kod_pipe_resolve("KOD_TEST_PIPE", "kilix-look-detect", storage,
                           sizeof(storage), argv, KOD_ARGV_MAX + 1u));
    CHECK(argv[1] == NULL);
    CHECK(strstr(argv[0], "kilix-look-detect") != NULL);
    (void)unsetenv("KOD_TEST_PIPE");

    /* Nothing to fall back on: refused. */
    CHECK(!kod_pipe_resolve("KOD_TEST_PIPE", NULL, storage, sizeof(storage),
                            argv, KOD_ARGV_MAX + 1u));
    return true;
}

/* A reply dripped out slower than the warm-up allowance fails at the
 * deadline, not when the drip finishes. */
static bool test_the_deadline_is_on_the_whole_read(void)
{
    kod_pipe *pipe = NULL;
    kod_pipe_options options;
    uint8_t request[64 * 64 * 4];
    uint8_t reply[KOD_REPLY_BYTES];
    struct timespec started;

    CHECK(setenv("FAKE_DRIP", "10:400", 1) == 0);
    kod_pipe_options_init(&options);
    options.argv = FAKE;
    options.extra = GEOMETRY;
    options.timeout_seconds = 1;
    options.warmup_seconds = 1;
    CHECK(kod_pipe_open(&pipe, &options));
    (void)unsetenv("FAKE_DRIP");
    (void)memset(request, 0, sizeof(request));
    (void)clock_gettime(CLOCK_MONOTONIC, &started);
    CHECK(!kod_pipe_call(pipe, request, sizeof(request), reply,
                         sizeof(reply)));
    CHECK(elapsed_ms_since(&started) < 2500);
    CHECK(kod_pipe_error(pipe) != NULL);
    CHECK(strstr(kod_pipe_error(pipe), "never answered") != NULL);
    /* Broken stays broken. */
    CHECK(!kod_pipe_send(pipe, request, sizeof(request)));
    CHECK(!kod_pipe_pending(pipe));
    kod_pipe_close(pipe);
    return true;
}

/* A child that dies holding a request is reported as gone, at once -
 * not as slow, ten seconds later. */
static bool test_a_child_that_exits_is_not_slow(void)
{
    static const char *const DIES[] = {
        "python3", "-c",
        "import sys; sys.stdin.buffer.read(16384); sys.exit(3)", NULL};
    kod_pipe *pipe = NULL;
    kod_pipe_options options;
    uint8_t request[64 * 64 * 4];
    uint8_t reply[KOD_REPLY_BYTES];
    struct timespec started;

    kod_pipe_options_init(&options);
    options.argv = DIES;
    options.timeout_seconds = 10;
    options.warmup_seconds = 10;
    CHECK(kod_pipe_open(&pipe, &options));
    (void)memset(request, 0, sizeof(request));
    (void)clock_gettime(CLOCK_MONOTONIC, &started);
    CHECK(!kod_pipe_call(pipe, request, sizeof(request), reply,
                         sizeof(reply)));
    CHECK(elapsed_ms_since(&started) < 5000);
    CHECK(kod_pipe_exited(pipe));
    CHECK(strstr(kod_pipe_error(pipe), "exited") != NULL);
    kod_pipe_close(pipe);

    /* And through the detector, the same fact in its own words. */
    {
        kod_detector *detector = NULL;
        kod_options detector_options;
        kod_box boxes[KOD_BOX_MAX];
        size_t count = 0u;

        kod_options_init(&detector_options);
        detector_options.argv = DIES;
        detector_options.size = 64;
        detector_options.timeout_seconds = 10;
        detector_options.warmup_seconds = 10;
        CHECK(kod_open(&detector, &detector_options));
        (void)clock_gettime(CLOCK_MONOTONIC, &started);
        CHECK(!kod_detect(detector, request, 64, 64, boxes, KOD_BOX_MAX,
                          &count));
        CHECK(elapsed_ms_since(&started) < 5000);
        CHECK(strstr(kod_error(detector), "exited") != NULL);
        kod_close(detector);
    }
    return true;
}

static bool test_pending_and_overdue_do_not_block(void)
{
    kod_pipe *pipe = NULL;
    kod_pipe_options options;
    uint8_t request[64 * 64 * 4];
    uint8_t reply[KOD_REPLY_BYTES];
    struct timespec started;

    kod_pipe_options_init(&options);
    options.argv = FAKE;
    options.extra = GEOMETRY;
    options.timeout_seconds = 10;
    CHECK(kod_pipe_open(&pipe, &options));
    (void)memset(request, 0, sizeof(request));
    (void)clock_gettime(CLOCK_MONOTONIC, &started);
    CHECK(kod_pipe_send(pipe, request, sizeof(request)));
    CHECK(!kod_pipe_overdue(pipe));
    while (!kod_pipe_pending(pipe)) {
        struct timespec pause = {0, 1000000L};

        CHECK(elapsed_ms_since(&started) < 10000);
        (void)nanosleep(&pause, NULL);
    }
    CHECK(kod_pipe_receive(pipe, reply, sizeof(reply)));
    kod_pipe_close(pipe);
    return true;
}

/* Class 99 is nobody's COCO class: dropped by the allowlist, reported
 * when the caller says it labels the classes itself. */
static bool test_any_class(void)
{
    kod_detector *detector = NULL;
    kod_options options;
    uint8_t *frame = calloc((size_t)64 * 64 * 4, 1u);
    kod_box boxes[KOD_BOX_MAX];
    size_t count = 99u;

    CHECK(frame != NULL);
    CHECK(setenv("FAKE_CLASS", "99", 1) == 0);
    kod_options_init(&options);
    options.argv = FAKE;
    options.size = 64;
    options.timeout_seconds = 10;
    CHECK(kod_open(&detector, &options));
    CHECK(kod_detect(detector, frame, 64, 64, boxes, KOD_BOX_MAX, &count));
    CHECK(count == 0u);
    kod_close(detector);

    options.any_class = true;
    CHECK(kod_open(&detector, &options));
    CHECK(kod_detect(detector, frame, 64, 64, boxes, KOD_BOX_MAX, &count));
    CHECK(count == 1u);
    CHECK(boxes[0].class_id == 99);
    CHECK(kod_label(99) == NULL);
    kod_close(detector);
    (void)unsetenv("FAKE_CLASS");
    free(frame);
    return true;
}

/* A caller's mistake is refused with a reason, and the detector goes on
 * working; a fault sets the same field and does not. */
static bool test_bad_arguments_are_refused_not_faults(void)
{
    kod_detector *detector = NULL;
    kod_options options;
    uint8_t *frame = calloc((size_t)64 * 64 * 4, 1u);
    kod_box boxes[KOD_BOX_MAX];
    kod_rect region = {0, 0, 64, 64};
    size_t count = 0u;
    bool done = false;

    CHECK(frame != NULL);
    kod_options_init(&options);
    options.argv = FAKE;
    options.size = 64;
    options.timeout_seconds = 10;
    CHECK(kod_open(&detector, &options));
    CHECK(!kod_detect(detector, NULL, 64, 64, boxes, KOD_BOX_MAX, &count));
    CHECK(kod_error(detector) != NULL);
    CHECK(!kod_detect_regions(detector, frame, 0, 64, &region, 1u, boxes,
                              KOD_BOX_MAX, &count));
    CHECK(kod_error(detector) != NULL);
    CHECK(!kod_offer(detector, frame, 64, 64, NULL, 0u));
    CHECK(!kod_take(detector, NULL, KOD_BOX_MAX, &count, &done));
    /* Still alive. */
    CHECK(kod_detect(detector, frame, 64, 64, boxes, KOD_BOX_MAX, &count));
    CHECK(count == 1u);
    kod_close(detector);
    free(frame);
    return true;
}

/* Not-a-number in any column is not a detection.  The fake takes its
 * score and box from the environment, and Python reads "nan" as NaN. */
static bool test_nan_rows_are_not_boxes(void)
{
    kod_detector *detector = NULL;
    kod_options options;
    uint8_t *frame = calloc((size_t)64 * 64 * 4, 1u);
    kod_box boxes[KOD_BOX_MAX];
    size_t count = 9u;

    CHECK(frame != NULL);
    kod_options_init(&options);
    options.argv = FAKE;
    options.size = 64;
    options.timeout_seconds = 10;
    CHECK(setenv("FAKE_SCORE", "nan", 1) == 0);
    CHECK(kod_open(&detector, &options));
    CHECK(unsetenv("FAKE_SCORE") == 0);
    CHECK(kod_detect(detector, frame, 64, 64, boxes, KOD_BOX_MAX, &count));
    CHECK(count == 0u);
    kod_close(detector);

    CHECK(setenv("FAKE_BOX", "nan,0.25,0.75,0.75", 1) == 0);
    CHECK(kod_open(&detector, &options));
    CHECK(unsetenv("FAKE_BOX") == 0);
    CHECK(kod_detect(detector, frame, 64, 64, boxes, KOD_BOX_MAX, &count));
    CHECK(count == 0u);
    kod_close(detector);
    free(frame);
    return true;
}

/* Every rectangle that does not come out is counted, including the ones
 * the merge table itself could not hold. */
static bool test_every_dropped_region_is_counted(void)
{
    kod_rect motion[40];
    kod_rect out[KOD_REGION_MAX];
    size_t dropped = 0u;
    size_t written;

    for (int i = 0; i < 40; i++) {
        motion[i].x = (i % 8) * 200;
        motion[i].y = (i / 8) * 200;
        motion[i].w = 10;
        motion[i].h = 10;
    }
    written = kod_regions(motion, 40u, 1600, 1000, 32, out, KOD_REGION_MAX,
                          &dropped);
    CHECK(written == KOD_REGION_MAX);
    CHECK(written + dropped == 40u);
    return true;
}

/* The public scaler: the fitted geometry of a real rectangle, and a
 * black square at scale 1 for a degenerate one. */
static bool test_the_public_scaler(void)
{
    uint8_t *frame = calloc((size_t)640 * 360 * 4, 1u);
    uint8_t square[32 * 32 * 4];
    kod_rect from = {100, 50, 64, 32};
    kod_rect empty = {0, 0, 0, 0};
    kod_fit fit;

    CHECK(frame != NULL);
    (void)memset(frame, 0xFF, (size_t)640 * 360 * 4);
    fit = kod_scale_into_square(frame, 640, 360, &from, square, 32);
    CHECK(fit.scale > 1.99f && fit.scale < 2.01f);
    CHECK(fit.offset_x == 0);
    CHECK(fit.offset_y == 8);
    CHECK(square[0] == 0u);                       /* letterbox row */
    CHECK(square[(8 * 32) * 4] == 0xFFu);         /* first drawn pixel */
    fit = kod_scale_into_square(frame, 640, 360, &empty, square, 32);
    CHECK(fit.scale == 1.0f && fit.offset_x == 0 && fit.offset_y == 0);
    CHECK(square[(8 * 32) * 4] == 0u);
    free(frame);
    return true;
}

static bool test_stalled_write_and_signal_disposition(void)
{
    static const char *const STALL[] = {"python3", "-c", "import time; time.sleep(30)", NULL};
    kod_pipe *pipe = NULL;
    kod_pipe_options options;
    struct sigaction before, after;
    struct timespec started;
    uint8_t *request = calloc(1024 * 1024, 1);
    CHECK(request != NULL);
    CHECK(sigaction(SIGPIPE, NULL, &before) == 0);
    kod_pipe_options_init(&options);
    options.argv = STALL;
    options.timeout_seconds = options.warmup_seconds = 1;
    CHECK(kod_pipe_open(&pipe, &options));
    CHECK(sigaction(SIGPIPE, NULL, &after) == 0);
    CHECK(before.sa_handler == after.sa_handler);
    (void)clock_gettime(CLOCK_MONOTONIC, &started);
    CHECK(!kod_pipe_send(pipe, request, 1024 * 1024));
    CHECK(elapsed_ms_since(&started) >= 800 && elapsed_ms_since(&started) < 2500);
    CHECK(strstr(kod_pipe_error(pipe), "read in time") != NULL);
    kod_pipe_close(pipe);
    free(request);
    return true;
}

static bool test_closed_stdio_and_broken_write(void)
{
    const pid_t child = fork();
    int status;
    CHECK(child >= 0);
    if (child == 0) {
        static const char *const ECHO[] = {"python3", "-c",
            "import os; os.write(1,os.read(0,1))", NULL};
        static const char *const CLOSED[] = {"python3", "-c",
            "import os,time; os.close(0); os.write(1,b'x'); time.sleep(30)", NULL};
        kod_pipe_options options;
        kod_pipe *pipe = NULL;
        uint8_t byte = 42;
        (void)close(STDIN_FILENO);
        (void)close(STDOUT_FILENO);
        (void)signal(SIGPIPE, SIG_DFL);
        kod_pipe_options_init(&options);
        options.argv = ECHO;
        if (!kod_pipe_open(&pipe, &options) ||
            !kod_pipe_call(pipe, &byte, 1, &byte, 1) || byte != 42) { _exit(1); }
        kod_pipe_close(pipe);
        options.argv = CLOSED;
        if (!kod_pipe_open(&pipe, &options) || !kod_pipe_receive(pipe, &byte, 1)) { _exit(2); }
        if (kod_pipe_send(pipe, &byte, 1) || kod_pipe_error(pipe) == NULL) { _exit(3); }
        kod_pipe_close(pipe);
        _exit(0);
    }
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    return true;
}

static bool test_child_descriptors_do_not_leak(void)
{
    static const char *const WAIT_EOF[] = {"python3", "-c",
        "import sys,signal; signal.signal(signal.SIGTERM,signal.SIG_IGN); "
        "sys.stdout.buffer.write(b'x'); sys.stdout.buffer.flush(); sys.stdin.buffer.read()", NULL};
    static const char *const READY[] = {"python3", "-c",
        "import os,time; os.write(1,b'x'); time.sleep(30)", NULL};
    kod_pipe_options options;
    kod_pipe *first = NULL, *second = NULL;
    uint8_t byte;
    struct timespec started;
    kod_pipe_options_init(&options);
    options.argv = WAIT_EOF;
    CHECK(kod_pipe_open(&first, &options));
    CHECK(kod_pipe_receive(first, &byte, 1));
    options.argv = READY;
    CHECK(kod_pipe_open(&second, &options));
    CHECK(kod_pipe_receive(second, &byte, 1));
    (void)clock_gettime(CLOCK_MONOTONIC, &started);
    kod_pipe_close(first);
    CHECK(elapsed_ms_since(&started) < 1500);
    kod_pipe_close(second);
    return true;
}

static bool test_close_reaps_stubborn_child(void)
{
    static const char *const STUBBORN[] = {"python3", "-c",
        "import os,signal,time; signal.signal(signal.SIGTERM,signal.SIG_IGN); "
        "os.write(1,b'x'); time.sleep(30)", NULL};
    kod_pipe_options options;
    kod_pipe *pipe = NULL;
    uint8_t byte;
    struct timespec started;
    kod_pipe_options_init(&options);
    options.argv = STUBBORN;
    CHECK(kod_pipe_open(&pipe, &options));
    CHECK(kod_pipe_receive(pipe, &byte, 1));
    (void)clock_gettime(CLOCK_MONOTONIC, &started);
    kod_pipe_close(pipe);
    CHECK(elapsed_ms_since(&started) < 3500);
    CHECK(waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD);
    return true;
}

static bool test_buffered_reply_and_steady_deadline(void)
{
    static const char *const ONCE[] = {"python3", "-c",
        "import os,time; os.read(0,1); os.write(1,b'x'); os.read(0,1); time.sleep(30)", NULL};
    kod_pipe_options options;
    kod_pipe *pipe = NULL;
    uint8_t byte = 0;
    struct timespec started;
    const struct timespec pause = {1, 200000000L};
    kod_pipe_options_init(&options);
    options.argv = ONCE;
    options.timeout_seconds = options.warmup_seconds = 1;
    CHECK(kod_pipe_open(&pipe, &options));
    CHECK(kod_pipe_send(pipe, &byte, 1));
    (void)nanosleep(&pause, NULL);
    CHECK(kod_pipe_overdue(pipe));
    CHECK(kod_pipe_pending(pipe));
    CHECK(kod_pipe_receive(pipe, &byte, 1));
    CHECK(kod_pipe_warm(pipe));
    CHECK(kod_pipe_send(pipe, &byte, 1));
    (void)clock_gettime(CLOCK_MONOTONIC, &started);
    CHECK(!kod_pipe_receive(pipe, &byte, 1));
    CHECK(elapsed_ms_since(&started) < 2500);
    CHECK(strstr(kod_pipe_error(pipe), "did not answer in time") != NULL);
    kod_pipe_close(pipe);
    return true;
}

static bool test_invalid_numeric_rows(void)
{
    static const char *const VALUES[] = {"nan", "inf", "1e30", "-1", "0.5"};
    kod_options options;
    uint8_t frame[64 * 64 * 4] = {0};
    kod_box boxes[KOD_BOX_MAX];
    kod_options_init(&options);
    options.argv = FAKE;
    options.size = 64;
    options.any_class = true;
    for (size_t i = 0; i < sizeof(VALUES) / sizeof(VALUES[0]); i++) {
        kod_detector *detector = NULL;
        size_t count = 1;
        CHECK(setenv("FAKE_CLASS", VALUES[i], 1) == 0);
        CHECK(kod_open(&detector, &options));
        (void)unsetenv("FAKE_CLASS");
        CHECK(kod_detect(detector, frame, 64, 64, boxes, KOD_BOX_MAX, &count));
        CHECK(count == 0);
        kod_close(detector);
    }
    return true;
}

static bool test_log_and_resolution_failures(void)
{
    static const char *const TOOL[] = {"python3", "-c", "pass", NULL};
    kod_pipe_options options;
    kod_pipe *pipe = NULL;
    char storage[2];
    const char *argv[2];
    kod_pipe_options_init(&options);
    options.argv = TOOL;
    options.log_path = "/dev/null/not-a-log";
    CHECK(!kod_pipe_open(&pipe, &options));
    CHECK(pipe == NULL);
    CHECK(!kod_pipe_resolve(NULL, "tool", storage, sizeof(storage), argv, 2));
    return true;
}

/* Ported from fc2b231. A box coordinate far outside the unit square is
 * rejected before any of it is scaled or cast. */
static bool test_out_of_range_box_rows(void)
{
    kod_detector *detector = NULL;
    kod_options options;
    uint8_t *frame = calloc((size_t)64 * 64 * 4, 1u);
    kod_box boxes[KOD_BOX_MAX];
    size_t count = 9u;

    CHECK(frame != NULL);
    kod_options_init(&options);
    options.argv = FAKE;
    options.size = 64;
    options.timeout_seconds = 10;
    CHECK(setenv("FAKE_BOX", "0.25,1e20,0.75,1e20", 1) == 0);
    CHECK(kod_open(&detector, &options));
    CHECK(unsetenv("FAKE_BOX") == 0);
    CHECK(kod_detect(detector, frame, 64, 64, boxes, KOD_BOX_MAX, &count));
    CHECK(count == 0u);
    kod_close(detector);
    free(frame);
    return true;
}

/* Ported from fc2b231. An origin near the top of the int range used to
 * overflow the fast path's index arithmetic. It must come back without a
 * fault and without reading outside the frame. */
static bool test_the_scaler_survives_a_huge_origin(void)
{
    uint8_t tiny[4 * 4 * 4];
    uint8_t out[8 * 8 * 4];
    const kod_rect huge = {2000000000, 2000000000, 2000000000, 2000000000};
    const kod_rect edge = {INT_MAX - 1, INT_MAX - 1, 2, 2};
    kod_fit fit;

    (void)memset(tiny, 0x11, sizeof(tiny));
    (void)memset(out, 0x77, sizeof(out));
    fit = kod_scale_into_square(tiny, 4, 4, &huge, out, 8);
    CHECK(fit.scale > 0.0f);
    for (size_t i = 0u; i < sizeof(out); i++) {
        CHECK(out[i] == 0u);
    }
    (void)memset(out, 0x77, sizeof(out));
    fit = kod_scale_into_square(tiny, 4, 4, &edge, out, 8);
    CHECK(fit.scale > 0.0f);
    for (size_t i = 0u; i < sizeof(out); i++) {
        CHECK(out[i] == 0u);
    }
    return true;
}

/* Ported from fc2b231. A detector that never reads its request fails
 * within the request deadline and says that it was the deadline. */
static bool test_a_stalled_detector_reports_the_deadline(void)
{
    static const char *const STALLS[] = {
        "python3", "-c", "import time; time.sleep(30)", NULL};
    kod_detector *detector = NULL;
    kod_options options;
    uint8_t *frame = calloc((size_t)320 * 320 * 4u, 1u);
    kod_box boxes[1];
    size_t count = 0u;
    struct timespec started;

    CHECK(frame != NULL);
    kod_options_init(&options);
    options.argv = STALLS;
    options.size = 320;
    options.timeout_seconds = 1;
    options.warmup_seconds = 1;
    CHECK(kod_open(&detector, &options));
    (void)clock_gettime(CLOCK_MONOTONIC, &started);
    CHECK(!kod_detect(detector, frame, 320, 320, boxes, 1u, &count));
    CHECK(elapsed_ms_since(&started) < 2500);
    CHECK(kod_error(detector) != NULL);
    CHECK(strstr(kod_error(detector), "deadline") != NULL);
    kod_close(detector);
    free(frame);
    return true;
}

int main(void)
{
    struct {
        const char *name;
        bool (*run)(void);
    } tests[] = {
        {"buffered reply and steady deadline", test_buffered_reply_and_steady_deadline},
        {"invalid numeric classes", test_invalid_numeric_rows},
        {"stalled write deadline and signal disposition", test_stalled_write_and_signal_disposition},
        {"closed stdio and broken write", test_closed_stdio_and_broken_write},
        {"descriptor lifetime", test_child_descriptors_do_not_leak},
        {"stubborn child is reaped", test_close_reaps_stubborn_child},
        {"log and resolution failures", test_log_and_resolution_failures},
        {"a reply comes back whole", test_a_reply_comes_back_whole},
        {"a missing tool never opens", test_a_missing_tool_never_opens},
        {"resolution: env words, bundled fallback, refusal",
         test_resolution},
        {"the deadline is on the whole read",
         test_the_deadline_is_on_the_whole_read},
        {"a child that exits is not slow",
         test_a_child_that_exits_is_not_slow},
        {"pending and overdue do not block",
         test_pending_and_overdue_do_not_block},
        {"any_class lets a non-COCO class through", test_any_class},
        {"bad arguments are refused, not faults",
         test_bad_arguments_are_refused_not_faults},
        {"nan rows are not boxes", test_nan_rows_are_not_boxes},
        {"every dropped region is counted",
         test_every_dropped_region_is_counted},
        {"the public scaler", test_the_public_scaler},
        {"out-of-range box rows are not boxes", test_out_of_range_box_rows},
        {"the scaler survives a huge origin",
         test_the_scaler_survives_a_huge_origin},
        {"a stalled detector reports the deadline",
         test_a_stalled_detector_reports_the_deadline},
    };
    int failed = 0;

    for (size_t i = 0u; i < sizeof(tests) / sizeof(tests[0]); i++) {
        if (tests[i].run()) {
            (void)printf("ok %s\n", tests[i].name);
        } else {
            (void)printf("FAIL %s\n", tests[i].name);
            failed++;
        }
    }
    return failed == 0 ? 0 : 1;
}
