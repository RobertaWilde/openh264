/* C-only smoke test for the GopReorg_* C ABI. Compiled with a C compiler and
 * linked against gop_reorg.cpp (C++ implementation, extern "C" entry points). */

#include "gop_reorg.h"

#include <stdio.h>

static int g_failures = 0;

static void check_int(const char* label, int actual, int expected) {
  if (actual != expected) {
    ++g_failures;
    printf("FAIL %s: %d != %d\n", label, actual, expected);
  }
}

int main(void) {
  const int32_t ref1[] = {0};
  const int32_t ref2[] = {0, 1};
  const int32_t ref3[] = {1};
  const int32_t ref5[] = {4};
  const int32_t ref6[] = {4, 5};
  const int32_t ref7[] = {5};

  GopReorgFrameDesc src[8];
  src[0].iSrcIndex = 0; src[0].eType = GOP_FRAME_IDR; src[0].iPoc = -1;
  src[0].iRefCount = 0; src[0].pRefSrc = NULL; src[0].bIsReference = 1;
  src[1].iSrcIndex = 1; src[1].eType = GOP_FRAME_P; src[1].iPoc = -1;
  src[1].iRefCount = 1; src[1].pRefSrc = ref1; src[1].bIsReference = 1;
  src[2].iSrcIndex = 2; src[2].eType = GOP_FRAME_B; src[2].iPoc = -1;
  src[2].iRefCount = 2; src[2].pRefSrc = ref2; src[2].bIsReference = 1;
  src[3].iSrcIndex = 3; src[3].eType = GOP_FRAME_P; src[3].iPoc = -1;
  src[3].iRefCount = 1; src[3].pRefSrc = ref3; src[3].bIsReference = 1;
  src[4].iSrcIndex = 4; src[4].eType = GOP_FRAME_IDR; src[4].iPoc = -1;
  src[4].iRefCount = 0; src[4].pRefSrc = NULL; src[4].bIsReference = 1;
  src[5].iSrcIndex = 5; src[5].eType = GOP_FRAME_P; src[5].iPoc = -1;
  src[5].iRefCount = 1; src[5].pRefSrc = ref5; src[5].bIsReference = 1;
  src[6].iSrcIndex = 6; src[6].eType = GOP_FRAME_B; src[6].iPoc = -1;
  src[6].iRefCount = 2; src[6].pRefSrc = ref6; src[6].bIsReference = 1;
  src[7].iSrcIndex = 7; src[7].eType = GOP_FRAME_P; src[7].iPoc = -1;
  src[7].iRefCount = 1; src[7].pRefSrc = ref7; src[7].bIsReference = 1;

  GopReorgSegment segments[2];
  segments[0].iBegin = 0; segments[0].iEnd = 4;
  segments[1].iBegin = 4; segments[1].iEnd = 8;

  GopReorgResult* result = NULL;
  int rc = GopReorg_ReorganizeSegments(src, 8, segments, 2, 0, &result);
  check_int("call rc", rc, 0);
  if (result == NULL) {
    printf("FAIL: null result\n");
    return 1;
  }
  check_int("status OK", result->eStatus, GOP_REORG_OK);
  check_int("out count", result->iOutFrameCount, 8);
  check_int("gop count", result->iGopCount, 2);
  check_int("row6 remap0", result->pRecords[6].pRemappedRef[0], 4);
  check_int("row6 remap1", result->pRecords[6].pRemappedRef[1], 5);
  check_int("row2 remap0", result->pRecords[2].pRemappedRef[0], 0);
  check_int("row2 remap1", result->pRecords[2].pRemappedRef[1], 1);

  FILE* dump = fopen("/tmp/gop_reorg_c_smoke_dump.txt", "wb");
  if (dump != NULL) {
    GopReorg_DumpTable(result, dump);
    fclose(dump);
  }
  GopReorg_FreeResult(result);

  rc = GopReorg_ReorganizeSegments(src, 8, segments, 2, 7, &result);
  check_int("bad policy rc", rc, -1);
  rc = GopReorg_ReorganizeSegments(NULL, 8, segments, 2, 0, &result);
  check_int("null src rc", rc, -1);

  if (g_failures == 0) {
    printf("GOP_REORG_C_SMOKE_PASSED\n");
    return 0;
  }
  printf("GOP_REORG_C_SMOKE_FAILED (%d)\n", g_failures);
  return 1;
}
