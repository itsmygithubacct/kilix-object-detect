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
