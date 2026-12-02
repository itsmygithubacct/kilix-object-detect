#include "kilix_rtsp.h"
#include <stdint.h>
#include <string.h>

/* Simulate a producer reusing its slot as soon as watch releases it. */
static uint8_t slot[64*64*4];
const uint8_t *__real_krtsp_source_borrow(krtsp_source *, int *);
void __real_krtsp_source_release(krtsp_source *);
const uint8_t *__wrap_krtsp_source_borrow(krtsp_source *source, int *age);
void __wrap_krtsp_source_release(krtsp_source *source);
const uint8_t *__wrap_krtsp_source_borrow(krtsp_source *source, int *age)
{
    if (!__real_krtsp_source_borrow(source, age)) return NULL;
    memset(slot, 64, sizeof(slot));
    return slot;
}
void __wrap_krtsp_source_release(krtsp_source *source)
{
    __real_krtsp_source_release(source);
    memset(slot, 192, sizeof(slot));
}

/* A headless terminal for testing input while the classifier is busy. */
#include "kod_ui.h"
#include <stdlib.h>
#include <unistd.h>
static int busy_frames;
bool __wrap_kod_ui_open(kod_ui **ui);
void __wrap_kod_ui_close(kod_ui *ui);
int __wrap_kod_ui_key(kod_ui *ui);
bool __wrap_kod_ui_present(kod_ui *ui, const uint8_t *bgra, int width, int height,
                           const kod_ui_status *status);
bool __wrap_kod_ui_open(kod_ui **ui)
{
    *ui = (kod_ui *)(void *)&busy_frames;
    return true;
}
void __wrap_kod_ui_close(kod_ui *ui) { (void)ui; }
int __wrap_kod_ui_key(kod_ui *ui)
{
    (void)ui;
    char key;
    if (busy_frames >= 2 && read(STDIN_FILENO, &key, 1) == 1) return key;
    return 0;
}
bool __wrap_kod_ui_present(kod_ui *ui, const uint8_t *bgra, int width, int height,
                           const kod_ui_status *status)
{
    (void)ui; (void)bgra; (void)width; (void)height; (void)status;
    const char *marker = getenv("TEST_BUSY_MARKER");
    if (marker && access(marker, F_OK) == 0) ++busy_frames;
    return true;
}

#include "kod_app.h"
#include <stdio.h>
bool __real_kod_write_ppm(const char *path, const uint8_t *bgra, int width, int height);
bool __wrap_kod_write_ppm(const char *path, const uint8_t *bgra, int width, int height);
bool __wrap_kod_write_ppm(const char *path, const uint8_t *bgra, int width, int height)
{
    if (getenv("TEST_PPM_PATH")) printf("ppm-path %s\n", path);
    return __real_kod_write_ppm(path, bgra, width, height);
}
