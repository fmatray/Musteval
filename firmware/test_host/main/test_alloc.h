/* Allocation-failure injection for host tests (`02-firmware.md` §store).
 *
 * On a device the heap is 300 KiB shared with WiFi, TLS and the LLM body, so a
 * `malloc` returning NULL is a real state, not a hypothetical. Every JSON
 * builder must report it instead of dereferencing it. `cJSON_InitHooks` is the
 * injection point cJSON already offers, so the production code needs no seam and
 * no guard it would not otherwise have.
 *
 * Unity's assertions `longjmp`, so a failing one skips the rest of the test body.
 * Every injected hook is therefore disarmed *before* the asserting call, never
 * after it: one leaked hook would make every later test allocate from a broken
 * allocator. */
#ifndef TEST_ALLOC_H
#define TEST_ALLOC_H

#include <stdlib.h>

#include "cJSON.h" /* fault injection only: `json_*` stays the public contract */

static int  s_fail_at = -1;   /* allocation index to fail, -1 for none */
static bool s_fail_all = false;
static int  s_allocs = 0;

static void *CJSON_CDECL counting_malloc(size_t sz)
{
    int idx = s_allocs++;
    if (s_fail_all) return NULL;
    if (s_fail_at >= 0 && idx == s_fail_at) return NULL;
    return malloc(sz);
}

static void CJSON_CDECL plain_free(void *p) { free(p); }

static void hooks_install(void)
{
    cJSON_Hooks hooks = { counting_malloc, plain_free };
    cJSON_InitHooks(&hooks);
}

static void hooks_reset(void)
{
    s_fail_at = -1;
    s_fail_all = false;
    cJSON_InitHooks(NULL); /* restore cJSON's own malloc/free */
}

#endif /* TEST_ALLOC_H */
