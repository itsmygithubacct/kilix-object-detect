#include "kod_app.h"

#include "soft_raster.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <time.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/* ---------------------------------- paths -------------------------------- */

bool kod_paths_home(char *out, size_t size)
{
    const char *override_home = getenv("KILIX_LOOK_HOME");

    if (out == NULL || size == 0u) {
        return false;
    }
    if (override_home != NULL && override_home[0] != '\0') {
        if (snprintf(out, size, "%s", override_home) < 0) {
            return false;
        }
    } else {
        const char *base = getenv("XDG_DATA_HOME");

        if (base != NULL && base[0] != '\0') {
            if (snprintf(out, size, "%s/gpu_terminal/kilix-object-detect",
                         base) < 0) {
                return false;
            }
        } else {
            const char *home = getenv("HOME");

            if (home == NULL || home[0] == '\0') {
                return false;
            }
            if (snprintf(out, size,
                         "%s/.local/gpu_terminal/kilix-object-detect",
                         home) < 0) {
                return false;
            }
        }
    }
    if (mkdir(out, 0700) != 0) {
        struct stat info;

        if (stat(out, &info) != 0 || !S_ISDIR(info.st_mode)) {
            return false;
        }
    }
    return true;
}

bool kod_paths_file(char *out, size_t size, const char *name)
{
    char home[KOD_PATH_MAX];

    if (out == NULL || name == NULL || !kod_paths_home(home, sizeof(home))) {
        return false;
    }
    return snprintf(out, size, "%s/%s", home, name) > 0;
}

void kod_redact(const char *source, char *out, size_t size)
{
    const char *scheme_end;
    const char *at;

    if (out == NULL || size == 0u) {
        return;
    }
    if (source == NULL) {
        out[0] = '\0';
        return;
    }
    scheme_end = strstr(source, "://");
    at = strrchr(source, '@');
    if (scheme_end == NULL || at == NULL || at < scheme_end) {
        (void)snprintf(out, size, "%s", source);
        return;
    }
    (void)snprintf(out, size, "%.*s://***@%s", (int)(scheme_end - source),
                   source, at + 1);
}

/* --------------------------------- grabbing ------------------------------ */

/* One decoder, with stdout owned by the caller until close. */
extern char **environ;

bool kod_reader_open(kod_reader *reader, char *const argv[])
{
    int fds[2];
    posix_spawn_file_actions_t actions;
    if (pipe(fds) != 0) return false;
    /* Keep file actions independent of which stdio descriptors were open. */
    for (int i = 0; i < 2; ++i) {
        int fd = fcntl(fds[i], F_DUPFD_CLOEXEC, 3);
        if (fd < 0) { close(fds[0]); close(fds[1]); return false; }
        close(fds[i]);
        fds[i] = fd;
    }
    bool ok = false;
    if (posix_spawn_file_actions_init(&actions) == 0) {
        ok = posix_spawn_file_actions_adddup2(&actions, fds[1], STDOUT_FILENO) == 0 &&
             posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null",
                                              O_WRONLY, 0) == 0 &&
             posix_spawnp(&reader->child, argv[0], &actions, NULL, argv, environ) == 0;
        posix_spawn_file_actions_destroy(&actions);
    }
    close(fds[1]);
    if (!ok) { close(fds[0]); return false; }
    reader->fd = fds[0];
    return true;
}

bool kod_reader_close(kod_reader *reader, bool cancel)
{
    if (reader->child <= 0) return false;
    close(reader->fd);
    if (cancel) (void)kill(reader->child, SIGKILL);
    int status;
    pid_t ended;
    do { ended = waitpid(reader->child, &status, 0); } while (ended < 0 && errno == EINTR);
    reader->child = 0;
    return ended > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

/* ffmpeg writes the selected, autorotated frame as one binary PPM. */
static int64_t monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int remaining_ms(int64_t deadline)
{
    int64_t left = deadline - monotonic_ms();
    return left <= 0 ? 0 : left > INT_MAX ? INT_MAX : (int)left;
}

static bool read_bytes(int fd, uint8_t *out, size_t length, int64_t deadline)
{
    while (length > 0u) {
        struct pollfd ready = {fd, POLLIN, 0};
        int left = remaining_ms(deadline);
        if (left == 0) return false;
        int rc = poll(&ready, 1, left);
        if (rc < 0 && errno == EINTR) continue;
        if (rc <= 0) return false;
        ssize_t n = read(fd, out, length);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        length -= (size_t)n;
        out += n;
    }
    return true;
}

static bool ppm_header(int fd, int *width, int *height, int64_t deadline)
{
    char header[80];
    int lines = 0;
    for (size_t i = 0; i + 1 < sizeof(header); ++i) {
        if (!read_bytes(fd, (uint8_t *)&header[i], 1, deadline)) return false;
        if (header[i] == '\n' && ++lines == 3) {
            int consumed = 0;
            header[i + 1] = 0;
            return sscanf(header, "P6\n%d %d\n255\n%n", width, height, &consumed) == 2 &&
                   (size_t)consumed == i + 1 && *width > 0 && *height > 0;
        }
    }
    return false;
}

static bool finish_frame(kod_reader *reader, int64_t deadline)
{
    int status;
    while (remaining_ms(deadline) > 0) {
        pid_t ended = waitpid(reader->child, &status, WNOHANG);
        if (ended == reader->child) {
            reader->child = 0;
            close(reader->fd);
            return WIFEXITED(status) && WEXITSTATUS(status) == 0;
        }
        if (ended < 0 && errno != EINTR) break;
        struct timespec pause = {0, 5000000};
        nanosleep(&pause, NULL);
    }
    (void)kod_reader_close(reader, true);
    return false;
}

uint8_t *kod_grab(const char *source, int *width, int *height, int seconds,
                  const char **reason)
{
    int64_t deadline = monotonic_ms() + (int64_t)(seconds > 0 ? seconds : 30) * 1000;
    kod_reader reader = {0};
    char *args[] = {"ffmpeg", "-nostdin", "-v", "error", "-i", (char *)source,
                    "-map", "0:v:0", "-frames:v", "1", "-vcodec", "ppm",
                    "-f", "image2pipe", "pipe:1", NULL};
    if (reason) *reason = "cannot decode an image from the source";
    if (!source || !width || !height || !kod_reader_open(&reader, args)) return NULL;

    uint8_t *frame = NULL;
    size_t pixels = 0;
    if (ppm_header(reader.fd, width, height, deadline) &&
        (size_t)*width <= SIZE_MAX / 4u / (size_t)*height) {
        pixels = (size_t)*width * (size_t)*height;
        frame = malloc(pixels * 4u);
    }
    bool complete = frame != NULL && read_bytes(reader.fd, frame, pixels * 3u, deadline);
    if (!complete || !finish_frame(&reader, deadline)) {
        if (reader.child > 0) (void)kod_reader_close(&reader, true);
        if (reason && remaining_ms(deadline) == 0) *reason = "image acquisition timed out";
        free(frame);
        return NULL;
    }
    /* Expand RGB to BGRA backwards in the same allocation. */
    for (size_t i = pixels; i-- > 0;) {
        uint8_t r = frame[3*i], g = frame[3*i+1], b = frame[3*i+2];
        frame[4*i] = b;
        frame[4*i+1] = g;
        frame[4*i+2] = r;
        frame[4*i+3] = 255;
    }
    if (reason) *reason = NULL;
    return frame;
}

/* --------------------------------- drawing ------------------------------- */

/*
 * Labels only.  The outlines and their colours come from the library, so
 * a box drawn by the recorder and a box drawn by the analyzer cannot
 * disagree about what colour a person is.
 */
void kod_draw_labels(
    uint8_t *bgra, int width, int height, const kod_box *boxes, size_t count)
{
    sr_canvas canvas;

    if (bgra == NULL || boxes == NULL || width <= 0 || height <= 0) {
        return;
    }
    /* Wrapped rather than copied: sr_canvas is 32-bit BGRA in memory,
     * which is exactly what arrived from the decoder. */
    sr_canvas_wrap(&canvas, (uint32_t *)(void *)bgra, width, height);
    for (size_t i = 0u; i < count; i++) {
        const char *label = kod_label(boxes[i].class_id);
        char text[64];
        int text_y = boxes[i].at.y - 14;

        if (label == NULL) {
            continue;
        }
        (void)snprintf(text, sizeof(text), "%s %.2f", label,
                       (double)boxes[i].score);
        /* Inside the box when there is no room above it, which there
         * never is for anything standing at the top of the frame. */
        if (text_y < 0) {
            text_y = boxes[i].at.y + 2;
        }
        sr_fill_rect(&canvas, (float)boxes[i].at.x, (float)text_y,
                     (float)sr_text_width_in(SR_FONT_FIXED_8X16, text, 1) + 4.0f,
                     14.0f, 0x000000u, 0.55f);
        sr_text(&canvas, (float)boxes[i].at.x + 2.0f, (float)text_y, text,
                kod_class_colour(boxes[i].class_id), 1.0f, 1);
    }
}

bool kod_write_ppm(const char *path, const uint8_t *bgra, int width,
                   int height)
{
    sr_canvas canvas;

    if (path == NULL || bgra == NULL) {
        return false;
    }
    /* Wrapped rather than copied, exactly as the label drawing does: the
     * raster library's canvas is 32-bit BGRA in memory, which is what
     * arrived from the decoder, and its writer already produces the P6
     * bytes the selftest pins - in whole chunks rather than a call per
     * channel. */
    sr_canvas_wrap(&canvas, (uint32_t *)(void *)bgra, width, height);
    return sr_write_ppm(&canvas, path);
}
