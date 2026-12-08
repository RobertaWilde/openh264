// Standalone verification for the GOP reorganization module.
//
// Build/run: ./test/gop_reorg/run_checks.sh
// The harness has no gtest dependency so the boundary cases and the 10000-frame
// / 500 ms gate can be verified in a plain toolchain.

#include "gop_reorg.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace openh264::gop;

namespace {

int g_checkCount = 0;
int g_failureCount = 0;

#define GOP_CHECK(cond)                                                                          \
  do {                                                                                           \
    ++g_checkCount;                                                                              \
    if (!(cond)) {                                                                               \
      ++g_failureCount;                                                                          \
      std::printf("  FAIL %s:%d: CHECK(%s)\n", __FILE__, __LINE__, #cond);                      \
    }                                                                                            \
  } while (0)

#define GOP_CHECK_EQ(actual, expected)                                                           \
  do {                                                                                           \
    long long g_actual = static_cast<long long>(actual);                                         \
    long long g_expected = static_cast<long long>(expected);                                     \
    ++g_checkCount;                                                                              \
    if (g_actual != g_expected) {                                                                \
      ++g_failureCount;                                                                         \
      std::printf("  FAIL %s:%d: %s == %s (%lld != %lld)\n", __FILE__, __LINE__, #actual,       \
                   #expected, g_actual, g_expected);                                              \
    }                                                                                            \
  } while (0)

SFrameDesc Frame(int32_t src, EGopFrameType type, std::initializer_list<int32_t> refs,
                int32_t poc = -1, bool isReference = true) {
  return SFrameDesc(src, type, refs, poc, isReference);
}

const SFrameRecord* FindSrc(const SReorgReport& report, int32_t srcFrame) {
  for (size_t i = 0; i < report.records.size(); ++i) {
    if (report.records[i].srcFrame == srcFrame) {
      return &report.records[i];
    }
  }
  return NULL;
}

const SIntegrityIssue* FindIssue(const SReorgReport& report, EGopIssueCode code,
                                 int32_t refSrc = -999) {
  for (size_t i = 0; i < report.issues.size(); ++i) {
    if (report.issues[i].code == code && (refSrc == -999 || report.issues[i].refSrc == refSrc)) {
      return &report.issues[i];
    }
  }
  return NULL;
}

bool RemapEquals(const SFrameRecord& row, std::initializer_list<int32_t> expected) {
  if (static_cast<int32_t>(row.remappedRef.size()) != static_cast<int32_t>(expected.size())) {
    return false;
  }
  size_t i = 0;
  for (int32_t value : expected) {
    if (row.remappedRef[i++] != value) {
      return false;
    }
  }
  return true;
}

/* Two closed GOPs of four frames each:
 * 0 IDR, 1 P(0), 2 B(0,1), 3 P(1) | 4 IDR, 5 P(4), 6 B(4,5), 7 P(5). */
std::vector<SFrameDesc> BuildClosedTwoGops() {
  return {
      Frame(0, GOP_FRAME_IDR, {}),
      Frame(1, GOP_FRAME_P, {0}),
      Frame(2, GOP_FRAME_B, {0, 1}),
      Frame(3, GOP_FRAME_P, {1}),
      Frame(4, GOP_FRAME_IDR, {}),
      Frame(5, GOP_FRAME_P, {4}),
      Frame(6, GOP_FRAME_B, {4, 5}),
      Frame(7, GOP_FRAME_P, {5}),
  };
}

/* Open-GOP stream: GOP0 closes with IDR at 0; GOP1 starts with a non-IDR I
 * anchor at 4 that does not reset the chain, and frame 5 references the tail
 * of GOP0 (source 3) across the open boundary. IDR at 9 closes GOP2. */
std::vector<SFrameDesc> BuildOpenGopStream() {
  return {
      Frame(0, GOP_FRAME_IDR, {}),
      Frame(1, GOP_FRAME_P, {0}),
      Frame(2, GOP_FRAME_B, {0, 1}),
      Frame(3, GOP_FRAME_P, {1}),
      Frame(4, GOP_FRAME_OPEN_I, {}),
      Frame(5, GOP_FRAME_B, {3, 4}),
      Frame(6, GOP_FRAME_P, {4}),
      Frame(7, GOP_FRAME_B, {4, 6}),
      Frame(8, GOP_FRAME_P, {6}),
      Frame(9, GOP_FRAME_IDR, {}),
      Frame(10, GOP_FRAME_P, {9}),
  };
}

/* Long valid chain with IDR every gopLength frames; deterministic P/B pattern. */
std::vector<SFrameDesc> BuildLongChain(int32_t frameCount, int32_t gopLength) {
  std::vector<SFrameDesc> frames;
  frames.reserve(frameCount);
  for (int32_t i = 0; i < frameCount; ++i) {
    int32_t phase = i % gopLength;
    if (phase == 0) {
      frames.push_back(Frame(i, GOP_FRAME_IDR, {}));
    } else if (phase % 3 == 2) {
      frames.push_back(Frame(i, GOP_FRAME_B, {i - 1, i - 2}));
    } else {
      frames.push_back(Frame(i, GOP_FRAME_P, {i - 1}));
    }
  }
  return frames;
}

/* Four closed GOPs of four frames with ascending reference sets, matching the
 *  hand-built two-GOP scenario:
 *  a IDR; a+1 P(a); a+2 B(a,a+1); a+3 P(a+1). */
std::vector<SFrameDesc> BuildCleanFourGops() {
  std::vector<SFrameDesc> frames;
  for (int32_t g = 0; g < 4; ++g) {
    int32_t a = g * 4;
    frames.push_back(Frame(a, GOP_FRAME_IDR, {}));
    frames.push_back(Frame(a + 1, GOP_FRAME_P, {a}));
    frames.push_back(Frame(a + 2, GOP_FRAME_B, {a, a + 1}));
    frames.push_back(Frame(a + 3, GOP_FRAME_P, {a + 1}));
  }
  return frames;
}

/* ---- Table structure and remapping ------------------------------------ */

void TestTableColumnsAndRemap() {
  std::printf("\n[test] table columns (frame/type/ref-set/remapped) and GOP reassembly\n");
  CGopReorganizer reorg;
  GOP_CHECK_EQ(reorg.SetSourceFrames(BuildClosedTwoGops()), GOP_REORG_OK);

  /* Concatenate the two whole GOP segments in source order. */
  std::vector<SEditSegment> segments = {SEditSegment(0, 4), SEditSegment(4, 8)};
  SReorgReport report;
  EGopReorgStatus status = reorg.ReorganizeSegments(segments, GOP_POLICY_STRICT, &report);
  GOP_CHECK_EQ(status, GOP_REORG_OK);
  GOP_CHECK_EQ(report.records.size(), 8u);
  GOP_CHECK_EQ(report.issues.size(), 0u);
  GOP_CHECK_EQ(report.gops.size(), 2u);

  const SFrameRecord* row2 = FindSrc(report, 2);
  const SFrameRecord* row6 = FindSrc(report, 6);
  GOP_CHECK(row2 != NULL && row6 != NULL);
  GOP_CHECK_EQ(row2->outFrame, 2);
  GOP_CHECK_EQ(row2->type, GOP_FRAME_B);
  GOP_CHECK(RemapEquals(*row2, {0, 1})); /* reference set preserved as source ids */
  GOP_CHECK(RemapEquals(*row2, {0, 1})); /* remapped column identical under identity order */
  GOP_CHECK(RemapEquals(*row6, {4, 5}));
  GOP_CHECK_EQ(report.gops[0].anchorOut, 0);
  GOP_CHECK_EQ(report.gops[0].anchorSrc, 0);
  GOP_CHECK_EQ(report.gops[0].anchorType, GOP_FRAME_IDR);
  GOP_CHECK_EQ(report.gops[0].lastOut, 3);
  GOP_CHECK_EQ(report.gops[1].anchorOut, 4);
  GOP_CHECK_EQ(report.gops[1].anchorSrc, 4);
  GOP_CHECK_EQ(report.gops[1].firstOut, 4);
  GOP_CHECK_EQ(report.gops[1].lastOut, 7);
  GOP_CHECK(!report.gops[1].openGop);

  /* Swap the two self-contained closed GOPs: output order is GOP1 then GOP0.
   *  Every reference must be remapped to its new output position. */
  std::vector<SEditSegment> swapped = {SEditSegment(4, 8), SEditSegment(0, 4)};
  SReorgReport swappedReport;
  status = reorg.ReorganizeSegments(swapped, GOP_POLICY_STRICT, &swappedReport);
  GOP_CHECK_EQ(status, GOP_REORG_OK);
  GOP_CHECK_EQ(swappedReport.records[0].srcFrame, 4);
  GOP_CHECK_EQ(swappedReport.records[4].srcFrame, 0);
  GOP_CHECK(RemapEquals(*FindSrc(swappedReport, 5), {0}));   /* src4 -> out0 */
  GOP_CHECK(RemapEquals(*FindSrc(swappedReport, 6), {0, 1})); /* src4->0, src5->1 */
  GOP_CHECK(RemapEquals(*FindSrc(swappedReport, 7), {1}));
  GOP_CHECK(RemapEquals(*FindSrc(swappedReport, 1), {4}));   /* src0 -> out4 */
  GOP_CHECK(RemapEquals(*FindSrc(swappedReport, 2), {4, 5}));
  GOP_CHECK(RemapEquals(*FindSrc(swappedReport, 3), {5}));
  GOP_CHECK_EQ(swappedReport.gops[0].anchorSrc, 4);
  GOP_CHECK_EQ(swappedReport.gops[1].anchorSrc, 0);
}

/* ---- Boundary 1: first frame is not a keyframe ------------------------ */

void TestBoundaryFirstFrameNotKey() {
  std::printf("\n[test] boundary 1: first frame of the cut is not a keyframe\n");
  CGopReorganizer reorg;
  GOP_CHECK_EQ(reorg.SetSourceFrames(BuildClosedTwoGops()), GOP_REORG_OK);

  /* Cut [2,8): the new stream starts at B-frame src2 whose references 0,1
   *  live outside the selected range. */
  std::vector<SEditSegment> cut = {SEditSegment(2, 8)};
  SReorgReport report;
  EGopReorgStatus status = reorg.ReorganizeSegments(cut, GOP_POLICY_STRICT, &report);
  GOP_CHECK_EQ(status, GOP_REORG_ISSUES);
  GOP_CHECK(report.HasIssue(GOP_ISSUE_FIRST_FRAME_NOT_ANCHOR));
  const SIntegrityIssue* firstIssue = FindIssue(report, GOP_ISSUE_FIRST_FRAME_NOT_ANCHOR);
  GOP_CHECK(firstIssue != NULL);
  GOP_CHECK_EQ(firstIssue->outFrame, 0);
  GOP_CHECK_EQ(firstIssue->srcFrame, 2);
  GOP_CHECK(firstIssue->severity == GOP_SEVERITY_ERROR);
  GOP_CHECK(FindIssue(report, GOP_ISSUE_REF_FRAME_DISCARDED, 0) != NULL);
  GOP_CHECK(FindIssue(report, GOP_ISSUE_REF_FRAME_DISCARDED, 1) != NULL);
  const SFrameRecord* lead = FindSrc(report, 2);
  GOP_CHECK(lead != NULL);
  GOP_CHECK(RemapEquals(*lead, {GOP_REORG_REF_INVALID, GOP_REORG_REF_INVALID}));
  GOP_CHECK_EQ(report.gops[0].anchorOut, -1); /* leaderless orphan group */
  GOP_CHECK_EQ(report.gops[1].anchorOut, 2);  /* IDR src4 lands at output 2 */
  GOP_CHECK_EQ(report.gops[1].anchorSrc, 4);

  /* SNAP_TO_ANCHOR expands the cut start back to the nearest IDR at src0. */
  SReorgReport snapReport;
  status = reorg.ReorganizeSegments(cut, GOP_POLICY_SNAP_TO_ANCHOR, &snapReport);
  GOP_CHECK_EQ(status, GOP_REORG_OK);
  GOP_CHECK_EQ(snapReport.ErrorCount(), 0);
  GOP_CHECK_EQ(snapReport.records[0].srcFrame, 0);
  GOP_CHECK(RemapEquals(*FindSrc(snapReport, 2), {0, 1}));
  GOP_CHECK(RemapEquals(*FindSrc(snapReport, 6), {4, 5}));

  /* REFERENCE_CLOSURE pulls the omitted ancestors 0,1 in front of the cut. */
  SReorgReport closureReport;
  status = reorg.ReorganizeSegments(cut, GOP_POLICY_REFERENCE_CLOSURE, &closureReport);
  GOP_CHECK_EQ(status, GOP_REORG_OK);
  GOP_CHECK_EQ(closureReport.ErrorCount(), 0);
  GOP_CHECK_EQ(closureReport.records.size(), 8u);
  GOP_CHECK_EQ(closureReport.records[0].srcFrame, 0);
  GOP_CHECK_EQ(closureReport.records[1].srcFrame, 1);
  GOP_CHECK(RemapEquals(*FindSrc(closureReport, 2), {0, 1}));
}

/* ---- Boundary 2: a reference frame is deleted ------------------------- */

void TestBoundaryReferenceDeleted() {
  std::printf("\n[test] boundary 2: a referenced frame is deleted by the edit\n");
  std::vector<SFrameDesc> chain = {
      Frame(0, GOP_FRAME_IDR, {}),
      Frame(1, GOP_FRAME_P, {0}),
      Frame(2, GOP_FRAME_P, {1}),
      Frame(3, GOP_FRAME_P, {2}),
      Frame(4, GOP_FRAME_P, {3}),
  };
  CGopReorganizer reorg;
  GOP_CHECK_EQ(reorg.SetSourceFrames(chain), GOP_REORG_OK);

  /* Edit drops src1; the plan keeps 0,2,3,4. */
  const int32_t plan[] = {0, 2, 3, 4};
  SReorgReport report;
  EGopReorgStatus status = reorg.ReorganizeOrder(plan, 4, GOP_POLICY_STRICT, &report);
  GOP_CHECK_EQ(status, GOP_REORG_ISSUES);
  const SIntegrityIssue* missing = FindIssue(report, GOP_ISSUE_REF_FRAME_DISCARDED, 1);
  GOP_CHECK(missing != NULL);
  GOP_CHECK_EQ(missing->outFrame, 1); /* src2 is output row 1 */
  GOP_CHECK(RemapEquals(*FindSrc(report, 2), {GOP_REORG_REF_INVALID}));
  /* The broken chain propagates: dependents 2,3,4 cannot reach an anchor. */
  GOP_CHECK((FindSrc(report, 2)->issueFlags & (1u << GOP_ISSUE_CHAIN_ROOT_MISSING)) != 0);
  GOP_CHECK((FindSrc(report, 3)->issueFlags & (1u << GOP_ISSUE_CHAIN_ROOT_MISSING)) != 0);
  GOP_CHECK((FindSrc(report, 4)->issueFlags & (1u << GOP_ISSUE_CHAIN_ROOT_MISSING)) != 0);
  GOP_CHECK(report.HasIssue(GOP_ISSUE_CHAIN_ROOT_MISSING));

  /* Closure re-adds the deleted ancestor and remaps the whole chain. */
  SReorgReport closureReport;
  status = reorg.ReorganizeOrder(plan, 4, GOP_POLICY_REFERENCE_CLOSURE, &closureReport);
  GOP_CHECK_EQ(status, GOP_REORG_OK);
  GOP_CHECK_EQ(closureReport.ErrorCount(), 0);
  GOP_CHECK_EQ(closureReport.records.size(), 5u);
  GOP_CHECK_EQ(closureReport.records[1].srcFrame, 1);
  GOP_CHECK(RemapEquals(*FindSrc(closureReport, 2), {1}));
  GOP_CHECK(RemapEquals(*FindSrc(closureReport, 3), {2}));
  GOP_CHECK(RemapEquals(*FindSrc(closureReport, 4), {3}));

  /* Deleting one of two references leaves the other edge valid. */
  CGopReorganizer closed;
  GOP_CHECK_EQ(closed.SetSourceFrames(BuildClosedTwoGops()), GOP_REORG_OK);
  const int32_t dropFive[] = {0, 1, 2, 3, 4, 6, 7};
  SReorgReport dropReport;
  status = closed.ReorganizeOrder(dropFive, 7, GOP_POLICY_STRICT, &dropReport);
  GOP_CHECK_EQ(status, GOP_REORG_ISSUES);
  GOP_CHECK(FindIssue(dropReport, GOP_ISSUE_REF_FRAME_DISCARDED, 5) != NULL);
  GOP_CHECK(RemapEquals(*FindSrc(dropReport, 6), {4, GOP_REORG_REF_INVALID}));

  /* A reference index outside the table is a hard descriptor error that
   *  closure cannot repair because the frame does not exist. */
  std::vector<SFrameDesc> corrupt = {
      Frame(0, GOP_FRAME_IDR, {}),
      Frame(1, GOP_FRAME_P, {0}),
      Frame(2, GOP_FRAME_P, {99}),
  };
  CGopReorganizer corruptReorg;
  GOP_CHECK_EQ(corruptReorg.SetSourceFrames(corrupt), GOP_REORG_OK);
  const int32_t fullPlan[] = {0, 1, 2};
  SReorgReport corruptReport;
  status = corruptReorg.ReorganizeOrder(fullPlan, 3, GOP_POLICY_STRICT, &corruptReport);
  GOP_CHECK_EQ(status, GOP_REORG_ISSUES);
  GOP_CHECK(FindIssue(corruptReport, GOP_ISSUE_REF_INDEX_OUT_OF_RANGE, 99) != NULL);
  SReorgReport corruptClosure;
  status = corruptReorg.ReorganizeOrder(fullPlan, 3, GOP_POLICY_REFERENCE_CLOSURE, &corruptClosure);
  GOP_CHECK_EQ(status, GOP_REORG_ISSUES);
  GOP_CHECK(corruptClosure.HasIssue(GOP_ISSUE_REF_INDEX_OUT_OF_RANGE));
}

/* ---- Boundary 3: open GOP --------------------------------------------- */

void TestBoundaryOpenGop() {
  std::printf("\n[test] boundary 3: open GOP with cross-boundary references\n");
  CGopReorganizer reorg;
  GOP_CHECK_EQ(reorg.SetSourceFrames(BuildOpenGopStream()), GOP_REORG_OK);

  /* Full stream reorg: all chains resolve; the open boundary edge is reported
   *  as a warning with the open GOP annotated. */
  std::vector<SEditSegment> whole = {SEditSegment(0, 11)};
  SReorgReport full;
  EGopReorgStatus status = reorg.ReorganizeSegments(whole, GOP_POLICY_STRICT, &full);
  GOP_CHECK_EQ(status, GOP_REORG_OK);
  GOP_CHECK_EQ(full.ErrorCount(), 0);
  GOP_CHECK(full.WarningCount() >= 1);
  const SIntegrityIssue* cross = FindIssue(full, GOP_ISSUE_CROSS_OPEN_GOP_REF, 3);
  GOP_CHECK(cross != NULL);
  GOP_CHECK_EQ(cross->severity, GOP_SEVERITY_WARNING);
  GOP_CHECK_EQ(cross->outFrame, 5);
  GOP_CHECK_EQ(full.gops.size(), 3u);
  GOP_CHECK_EQ(full.gops[1].anchorType, GOP_FRAME_OPEN_I);
  GOP_CHECK(full.gops[1].openGop);
  GOP_CHECK(full.gops[1].crossBoundaryRef);
  GOP_CHECK(!full.gops[0].openGop);
  GOP_CHECK_EQ(full.gops[2].anchorType, GOP_FRAME_IDR);
  GOP_CHECK(RemapEquals(*FindSrc(full, 5), {3, 4}));

  /* Cutting exactly at the open anchor [4,9) drops source 3, which frame 5
   *  still references across the open boundary: the exact 花屏 hazard. The
   *  first frame itself is a keyframe, so no first-frame error is raised. */
  std::vector<SEditSegment> openCut = {SEditSegment(4, 9)};
  SReorgReport cut;
  status = reorg.ReorganizeSegments(openCut, GOP_POLICY_STRICT, &cut);
  GOP_CHECK_EQ(status, GOP_REORG_ISSUES);
  GOP_CHECK(!cut.HasIssue(GOP_ISSUE_FIRST_FRAME_NOT_ANCHOR));
  GOP_CHECK(FindIssue(cut, GOP_ISSUE_REF_FRAME_DISCARDED, 3) != NULL);
  GOP_CHECK_EQ(cut.gops.size(), 1u);
  GOP_CHECK_EQ(cut.gops[0].anchorType, GOP_FRAME_OPEN_I);
  GOP_CHECK(cut.gops[0].openGop);

  /* Snapping a later cut [5,9) to the nearest anchor only reaches the open
   *  I at src4; the cross-boundary reference stays broken. */
  std::vector<SEditSegment> lateCut = {SEditSegment(5, 9)};
  SReorgReport snap;
  status = reorg.ReorganizeSegments(lateCut, GOP_POLICY_SNAP_TO_ANCHOR, &snap);
  GOP_CHECK_EQ(status, GOP_REORG_ISSUES);
  GOP_CHECK_EQ(snap.records[0].srcFrame, 4);
  GOP_CHECK(FindIssue(snap, GOP_ISSUE_REF_FRAME_DISCARDED, 3) != NULL);

  /* Reference closure keeps the cross-boundary ancestor chain; the table now
   *  remaps src5's set {3,4} to output positions {2,3}. The open-boundary
   *  warning is retained as structural annotation. */
  SReorgReport closure;
  status = reorg.ReorganizeSegments(openCut, GOP_POLICY_REFERENCE_CLOSURE, &closure);
  GOP_CHECK_EQ(status, GOP_REORG_OK);
  GOP_CHECK_EQ(closure.ErrorCount(), 0);
  GOP_CHECK(closure.HasIssue(GOP_ISSUE_CROSS_OPEN_GOP_REF));
  GOP_CHECK_EQ(closure.records.size(), 8u);
  GOP_CHECK_EQ(closure.records[0].srcFrame, 0);
  GOP_CHECK_EQ(closure.records[1].srcFrame, 1);
  GOP_CHECK_EQ(closure.records[2].srcFrame, 3);
  GOP_CHECK_EQ(closure.records[3].srcFrame, 4);
  const SFrameRecord* row5 = FindSrc(closure, 5);
  GOP_CHECK(row5 != NULL);
  GOP_CHECK(RemapEquals(*row5, {2, 3}));
  GOP_CHECK_EQ(row5->refSrc.size(), 2u); /* reference set column untouched */
  GOP_CHECK_EQ(closure.gops.size(), 2u);
  GOP_CHECK(closure.gops[1].crossBoundaryRef);

  FILE* dump = std::fopen("/tmp/gop_reorg_open_dump.txt", "wb");
  GOP_CHECK(dump != NULL);
  if (dump != NULL) {
    CGopReorganizer::DumpTable(closure, dump);
    std::fclose(dump);
  }
  FILE* checkDump = std::fopen("/tmp/gop_reorg_open_dump.txt", "rb");
  if (checkDump != NULL) {
    std::string content;
    char buffer[512];
    while (std::fgets(buffer, sizeof(buffer), checkDump) != NULL) {
      content += buffer;
    }
    std::fclose(checkDump);
    GOP_CHECK(content.find("ref_set(src)") != std::string::npos);
    GOP_CHECK(content.find("OPEN_I") != std::string::npos);
    GOP_CHECK(content.find("CROSS_OPEN_GOP_REF") != std::string::npos);
  } else {
    GOP_CHECK(false);
  }
}

/* ---- Boundary 4: reorganization crossing GOP boundaries --------------- */

void TestBoundaryCrossGopBoundary() {
  std::printf("\n[test] boundary 4: reorganization spans GOP boundaries\n");
  CGopReorganizer reorg;
  GOP_CHECK_EQ(reorg.SetSourceFrames(BuildCleanFourGops()), GOP_REORG_OK);

  /* Pick GOP0 [0,4) and GOP2 [8,12): the edit crosses two GOP boundaries and
   *  skips GOP1 entirely. Each kept GOP is IDR-closed, so remapping is clean. */
  std::vector<SEditSegment> across = {SEditSegment(0, 4), SEditSegment(8, 12)};
  SReorgReport report;
  EGopReorgStatus status = reorg.ReorganizeSegments(across, GOP_POLICY_STRICT, &report);
  GOP_CHECK_EQ(status, GOP_REORG_OK);
  GOP_CHECK_EQ(report.records.size(), 8u);
  GOP_CHECK_EQ(report.issues.size(), 0u);
  GOP_CHECK_EQ(report.gops.size(), 2u);
  GOP_CHECK_EQ(report.gops[0].anchorOut, 0);
  GOP_CHECK_EQ(report.gops[1].anchorOut, 4);
  GOP_CHECK_EQ(report.gops[1].anchorSrc, 8);
  GOP_CHECK(RemapEquals(*FindSrc(report, 9), {4}));
  GOP_CHECK(RemapEquals(*FindSrc(report, 10), {4, 5}));
  GOP_CHECK(RemapEquals(*FindSrc(report, 11), {5}));

  /* A crossing cut that starts mid-GOP [2,10) is detected as a non-key start
   *  with dangling references even though it contains later IDRs. */
  std::vector<SEditSegment> midCut = {SEditSegment(2, 10)};
  SReorgReport bad;
  status = reorg.ReorganizeSegments(midCut, GOP_POLICY_STRICT, &bad);
  GOP_CHECK_EQ(status, GOP_REORG_ISSUES);
  GOP_CHECK(bad.HasIssue(GOP_ISSUE_FIRST_FRAME_NOT_ANCHOR));
  GOP_CHECK(FindIssue(bad, GOP_ISSUE_REF_FRAME_DISCARDED, 0) != NULL);
  GOP_CHECK(FindIssue(bad, GOP_ISSUE_REF_FRAME_DISCARDED, 1) != NULL);
  GOP_CHECK(FindSrc(bad, 4)->type == GOP_FRAME_IDR);

  /* Closure repairs the same crossing cut by restoring the lead chain. */
  SReorgReport fixed;
  status = reorg.ReorganizeSegments(midCut, GOP_POLICY_REFERENCE_CLOSURE, &fixed);
  GOP_CHECK_EQ(status, GOP_REORG_OK);
  GOP_CHECK_EQ(fixed.ErrorCount(), 0);
  GOP_CHECK_EQ(fixed.records.size(), 10u);
  GOP_CHECK_EQ(fixed.records[0].srcFrame, 0);
  GOP_CHECK(RemapEquals(*FindSrc(fixed, 2), {0, 1}));
  GOP_CHECK(RemapEquals(*FindSrc(fixed, 9), {8}));
}

/* ---- Performance gate: 10000 frames within 500 ms --------------------- */

void TestPerformance10k() {
  std::printf("\n[test] performance: 10000-frame reorganization budget 500 ms\n");
  const int32_t kFrames = 10000;
  CGopReorganizer reorg;
  GOP_CHECK_EQ(reorg.SetSourceFrames(BuildLongChain(kFrames, 50)), GOP_REORG_OK);

  /* Simulate an editor timeline: 100 contiguous clip segments of 100 frames. */
  std::vector<SEditSegment> segments;
  for (int32_t start = 0; start < kFrames; start += 100) {
    segments.push_back(SEditSegment(start, std::min(start + 100, kFrames)));
  }
  GOP_CHECK_EQ(segments.size(), 100u);

  int64_t bestUs = INT64_MAX;
  int64_t wallBestUs = INT64_MAX;
  SReorgReport report;
  for (int run = 0; run < 5; ++run) {
    auto wallBegin = std::chrono::steady_clock::now();
    EGopReorgStatus status = reorg.ReorganizeSegments(segments, GOP_POLICY_STRICT, &report);
    auto wallEnd = std::chrono::steady_clock::now();
    GOP_CHECK_EQ(status, GOP_REORG_OK);
    int64_t wallUs =
        std::chrono::duration_cast<std::chrono::microseconds>(wallEnd - wallBegin).count();
    bestUs = std::min(bestUs, report.reorgTimeUs);
    wallBestUs = std::min(wallBestUs, wallUs);
    std::printf("  run %d: core=%lld us wall=%lld us issues=%zu gops=%zu\n", run + 1,
               static_cast<long long>(report.reorgTimeUs), static_cast<long long>(wallUs),
               report.issues.size(), report.gops.size());
    GOP_CHECK(report.reorgTimeUs < 500000);
    GOP_CHECK(wallUs < 500000);
  }
  std::printf("  best core=%lld us (%.3f ms), best wall=%lld us (%.3f ms)\n",
              static_cast<long long>(bestUs), bestUs / 1000.0,
              static_cast<long long>(wallBestUs), wallBestUs / 1000.0);
  GOP_CHECK(bestUs < 500000);
  GOP_CHECK_EQ(report.records.size(), static_cast<size_t>(kFrames));
  GOP_CHECK_EQ(report.records[kFrames - 1].srcFrame, kFrames - 1);
  GOP_CHECK(RemapEquals(report.records[kFrames - 1], {kFrames - 2}));
  GOP_CHECK_EQ(report.gops.size(), 200u);
  std::printf("  PERF_GATE_10K_500MS: %s (best %.3f ms)\n",
              bestUs < 500000 ? "PASS" : "FAIL", bestUs / 1000.0);
}

/* ---- C ABI smoke ------------------------------------------------------ */

void TestCABI() {
  std::printf("\n[test] C ABI flatten/free/dump\n");
  const int32_t refs1[] = {0};
  const int32_t refs2[] = {0, 1};
  const int32_t refs3[] = {1};
  const int32_t refs5b[] = {4};
  const int32_t refs6[] = {4, 5};
  const int32_t refs7[] = {5};
  GopReorgFrameDesc src[8] = {};
  src[0] = {0, GOP_FRAME_IDR, -1, 0, NULL, 1};
  src[1] = {1, GOP_FRAME_P, -1, 1, refs1, 1};
  src[2] = {2, GOP_FRAME_B, -1, 2, refs2, 1};
  src[3] = {3, GOP_FRAME_P, -1, 1, refs3, 1};
  src[4] = {4, GOP_FRAME_IDR, -1, 0, NULL, 1};
  src[5] = {5, GOP_FRAME_P, -1, 1, refs5b, 1};
  src[6] = {6, GOP_FRAME_B, -1, 2, refs6, 1};
  src[7] = {7, GOP_FRAME_P, -1, 1, refs7, 1};

  GopReorgSegment segments[2] = {{0, 4}, {4, 8}};
  GopReorgResult* result = NULL;
  int rc = GopReorg_ReorganizeSegments(src, 8, segments, 2, GOP_POLICY_STRICT, &result);
  GOP_CHECK_EQ(rc, 0);
  GOP_CHECK(result != NULL);
  if (result != NULL) {
    GOP_CHECK_EQ(result->eStatus, GOP_REORG_OK);
    GOP_CHECK_EQ(result->iOutFrameCount, 8);
    GOP_CHECK_EQ(result->iGopCount, 2);
    GOP_CHECK_EQ(result->pRecords[6].iRemappedCount, 2);
    GOP_CHECK_EQ(result->pRecords[6].pRemappedRef[0], 4);
    GOP_CHECK_EQ(result->pRecords[6].pRemappedRef[1], 5);
    FILE* dump = std::fopen("/tmp/gop_reorg_cabi_dump.txt", "wb");
    if (dump != NULL) {
      GopReorg_DumpTable(result, dump);
      std::fclose(dump);
    }
    GopReorg_FreeResult(result);
  }
  GOP_CHECK_EQ(GopReorg_ReorganizeSegments(src, 8, segments, 2, 99, &result), -1);
  GOP_CHECK_EQ(GopReorg_ReorganizeSegments(NULL, 8, segments, 2, 0, &result), -1);
  GOP_CHECK_EQ(GopReorg_ReorganizeSegments(src, 8, segments, 2, 0, NULL), -1);
  GopReorg_FreeResult(NULL);
}

} // namespace

/* Print the mandatory table for the open-GOP closure case so a run of the
 *  checker shows the frame/type/reference-set/remapped-reference columns. */
void DemoPrintMandatoryTable() {
  std::printf("\n[demo] mandatory table for the open-GOP cut repaired by reference closure\n");
  CGopReorganizer reorg;
  if (reorg.SetSourceFrames(BuildOpenGopStream()) != GOP_REORG_OK) {
    std::printf("demo setup failed\n");
    return;
  }
  std::vector<SEditSegment> openCut = {SEditSegment(4, 9)};
  SReorgReport report;
  reorg.ReorganizeSegments(openCut, GOP_POLICY_REFERENCE_CLOSURE, &report);
  CGopReorganizer::DumpTable(report, stdout);
}

int main() {
  std::printf("OpenH264 GOP reorganization check\n");
  TestTableColumnsAndRemap();
  TestBoundaryFirstFrameNotKey();
  TestBoundaryReferenceDeleted();
  TestBoundaryOpenGop();
  TestBoundaryCrossGopBoundary();
  TestPerformance10k();
  TestCABI();
  DemoPrintMandatoryTable();

  std::printf("\n==================================================\n");
  std::printf("checks=%d failures=%d\n", g_checkCount, g_failureCount);
  if (g_failureCount == 0) {
    std::printf("GOP_REORG_ALL_CHECKS_PASSED\n");
    return 0;
  }
  std::printf("GOP_REORG_CHECKS_FAILED\n");
  return 1;
}
