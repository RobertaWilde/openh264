// Unit tests for the GOP structure reorganization and reference integrity
// validation module (codec/common/inc/gop_reorg.h). The zero-dependency runner
// in test/gop_reorg/ carries the same scenarios with a plain assertion
// harness; this file wires the feature into the OpenH264 gtest suite.

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <vector>

#include "gop_reorg.h"

using openh264::gop::CGopReorganizer;
using openh264::gop::EGopFrameType;
using openh264::gop::EGopIssueCode;
using openh264::gop::EGopReorgPolicy;
using openh264::gop::EGopReorgStatus;
using openh264::gop::SEditSegment;
using openh264::gop::SFrameDesc;
using openh264::gop::SFrameRecord;
using openh264::gop::SReorgReport;

namespace {

SFrameDesc MakeFrame(int32_t src, EGopFrameType type, std::initializer_list<int32_t> refs) {
  return SFrameDesc(src, type, refs);
}

const SFrameRecord* FindSrc(const SReorgReport& report, int32_t srcFrame) {
  for (size_t i = 0; i < report.records.size(); ++i) {
    if (report.records[i].srcFrame == srcFrame) {
      return &report.records[i];
    }
  }
  return NULL;
}

bool RemapIs(const SFrameRecord& row, std::initializer_list<int32_t> expected) {
  if (row.remappedRef.size() != expected.size()) {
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

std::vector<SFrameDesc> ClosedTwoGops() {
  return {
      MakeFrame(0, openh264::gop::GOP_FRAME_IDR, {}),
      MakeFrame(1, openh264::gop::GOP_FRAME_P, {0}),
      MakeFrame(2, openh264::gop::GOP_FRAME_B, {0, 1}),
      MakeFrame(3, openh264::gop::GOP_FRAME_P, {1}),
      MakeFrame(4, openh264::gop::GOP_FRAME_IDR, {}),
      MakeFrame(5, openh264::gop::GOP_FRAME_P, {4}),
      MakeFrame(6, openh264::gop::GOP_FRAME_B, {4, 5}),
      MakeFrame(7, openh264::gop::GOP_FRAME_P, {5}),
  };
}

std::vector<SFrameDesc> OpenGopStream() {
  return {
      MakeFrame(0, openh264::gop::GOP_FRAME_IDR, {}),
      MakeFrame(1, openh264::gop::GOP_FRAME_P, {0}),
      MakeFrame(2, openh264::gop::GOP_FRAME_B, {0, 1}),
      MakeFrame(3, openh264::gop::GOP_FRAME_P, {1}),
      MakeFrame(4, openh264::gop::GOP_FRAME_OPEN_I, {}),
      MakeFrame(5, openh264::gop::GOP_FRAME_B, {3, 4}),
      MakeFrame(6, openh264::gop::GOP_FRAME_P, {4}),
      MakeFrame(7, openh264::gop::GOP_FRAME_B, {4, 6}),
      MakeFrame(8, openh264::gop::GOP_FRAME_P, {6}),
      MakeFrame(9, openh264::gop::GOP_FRAME_IDR, {}),
      MakeFrame(10, openh264::gop::GOP_FRAME_P, {9}),
  };
}

std::vector<SFrameDesc> LongChain(int32_t frameCount, int32_t gopLength) {
  std::vector<SFrameDesc> frames;
  frames.reserve(frameCount);
  for (int32_t i = 0; i < frameCount; ++i) {
    int32_t phase = i % gopLength;
    if (phase == 0) {
      frames.push_back(MakeFrame(i, openh264::gop::GOP_FRAME_IDR, {}));
    } else if (phase % 3 == 2) {
      frames.push_back(MakeFrame(i, openh264::gop::GOP_FRAME_B, {i - 1, i - 2}));
    } else {
      frames.push_back(MakeFrame(i, openh264::gop::GOP_FRAME_P, {i - 1}));
    }
  }
  return frames;
}

} // namespace

TEST (GopReorg, TableCarriesTypeRefSetAndRemappedReferences) {
  CGopReorganizer reorg;
  ASSERT_EQ(reorg.SetSourceFrames(ClosedTwoGops()), openh264::gop::GOP_REORG_OK);

  std::vector<SEditSegment> segments = {SEditSegment(0, 4), SEditSegment(4, 8)};
  SReorgReport report;
  ASSERT_EQ(reorg.ReorganizeSegments(segments, EGopReorgPolicy::GOP_POLICY_STRICT, &report),
            openh264::gop::GOP_REORG_OK);

  ASSERT_EQ(report.records.size(), 8u);
  EXPECT_EQ(report.issues.size(), 0u);
  EXPECT_EQ(report.gops.size(), 2u);

  const SFrameRecord* row2 = FindSrc(report, 2);
  const SFrameRecord* row6 = FindSrc(report, 6);
  ASSERT_TRUE(row2 != NULL && row6 != NULL);
  EXPECT_EQ(row2->outFrame, 2);
  EXPECT_EQ(row2->type, openh264::gop::GOP_FRAME_B);
  EXPECT_TRUE(RemapIs(*row2, {0, 1}));
  EXPECT_TRUE(RemapIs(*row6, {4, 5}));
  EXPECT_EQ(report.gops[0].anchorType, openh264::gop::GOP_FRAME_IDR);
  EXPECT_EQ(report.gops[1].anchorOut, 4);
}

TEST (GopReorg, RemapsReferencesAfterSwappingWholeGops) {
  CGopReorganizer reorg;
  ASSERT_EQ(reorg.SetSourceFrames(ClosedTwoGops()), openh264::gop::GOP_REORG_OK);

  std::vector<SEditSegment> swapped = {SEditSegment(4, 8), SEditSegment(0, 4)};
  SReorgReport report;
  ASSERT_EQ(reorg.ReorganizeSegments(swapped, EGopReorgPolicy::GOP_POLICY_STRICT, &report),
            openh264::gop::GOP_REORG_OK);

  EXPECT_EQ(report.records[0].srcFrame, 4);
  EXPECT_EQ(report.records[4].srcFrame, 0);
  EXPECT_TRUE(RemapIs(*FindSrc(report, 6), {0, 1}));
  EXPECT_TRUE(RemapIs(*FindSrc(report, 2), {4, 5}));
  EXPECT_TRUE(RemapIs(*FindSrc(report, 3), {5}));
}

TEST (GopReorg, BoundaryFirstFrameNonKeyDetectedAndRepaired) {
  CGopReorganizer reorg;
  ASSERT_EQ(reorg.SetSourceFrames(ClosedTwoGops()), openh264::gop::GOP_REORG_OK);

  std::vector<SEditSegment> cut = {SEditSegment(2, 8)};
  SReorgReport strict;
  EXPECT_EQ(reorg.ReorganizeSegments(cut, EGopReorgPolicy::GOP_POLICY_STRICT, &strict),
            openh264::gop::GOP_REORG_ISSUES);
  EXPECT_TRUE(strict.HasIssue(EGopIssueCode::GOP_ISSUE_FIRST_FRAME_NOT_ANCHOR));
  EXPECT_TRUE(strict.HasIssue(EGopIssueCode::GOP_ISSUE_REF_FRAME_DISCARDED));
  EXPECT_TRUE(RemapIs(*FindSrc(strict, 2),
                      {GOP_REORG_REF_INVALID,
                       GOP_REORG_REF_INVALID}));
  EXPECT_EQ(strict.gops[0].anchorOut, -1);

  SReorgReport snapped;
  EXPECT_EQ(reorg.ReorganizeSegments(cut, EGopReorgPolicy::GOP_POLICY_SNAP_TO_ANCHOR, &snapped),
            openh264::gop::GOP_REORG_OK);
  EXPECT_EQ(snapped.records[0].srcFrame, 0);
  EXPECT_TRUE(RemapIs(*FindSrc(snapped, 2), {0, 1}));

  SReorgReport closed;
  EXPECT_EQ(reorg.ReorganizeSegments(cut, EGopReorgPolicy::GOP_POLICY_REFERENCE_CLOSURE, &closed),
            openh264::gop::GOP_REORG_OK);
  EXPECT_EQ(closed.ErrorCount(), 0);
  EXPECT_EQ(closed.records[0].srcFrame, 0);
}

TEST (GopReorg, BoundaryDeletedReferenceBreaksAndClosureRestoresChain) {
  std::vector<SFrameDesc> chain = {
      MakeFrame(0, openh264::gop::GOP_FRAME_IDR, {}),
      MakeFrame(1, openh264::gop::GOP_FRAME_P, {0}),
      MakeFrame(2, openh264::gop::GOP_FRAME_P, {1}),
      MakeFrame(3, openh264::gop::GOP_FRAME_P, {2}),
      MakeFrame(4, openh264::gop::GOP_FRAME_P, {3}),
  };
  CGopReorganizer reorg;
  ASSERT_EQ(reorg.SetSourceFrames(chain), openh264::gop::GOP_REORG_OK);

  const int32_t plan[] = {0, 2, 3, 4};
  SReorgReport broken;
  EXPECT_EQ(reorg.ReorganizeOrder(plan, 4, EGopReorgPolicy::GOP_POLICY_STRICT, &broken),
            openh264::gop::GOP_REORG_ISSUES);
  EXPECT_TRUE(broken.HasIssue(EGopIssueCode::GOP_ISSUE_REF_FRAME_DISCARDED));
  EXPECT_TRUE(broken.HasIssue(EGopIssueCode::GOP_ISSUE_CHAIN_ROOT_MISSING));
  EXPECT_TRUE(RemapIs(*FindSrc(broken, 2), {GOP_REORG_REF_INVALID}));

  SReorgReport repaired;
  EXPECT_EQ(reorg.ReorganizeOrder(plan, 4, EGopReorgPolicy::GOP_POLICY_REFERENCE_CLOSURE, &repaired),
            openh264::gop::GOP_REORG_OK);
  EXPECT_EQ(repaired.records.size(), 5u);
  EXPECT_TRUE(RemapIs(*FindSrc(repaired, 2), {1}));
  EXPECT_TRUE(RemapIs(*FindSrc(repaired, 4), {3}));
}

TEST (GopReorg, BoundaryOpenGopCrossBoundaryReference) {
  CGopReorganizer reorg;
  ASSERT_EQ(reorg.SetSourceFrames(OpenGopStream()), openh264::gop::GOP_REORG_OK);

  SReorgReport full;
  std::vector<SEditSegment> whole = {SEditSegment(0, 11)};
  ASSERT_EQ(reorg.ReorganizeSegments(whole, EGopReorgPolicy::GOP_POLICY_STRICT, &full),
            openh264::gop::GOP_REORG_OK);
  EXPECT_EQ(full.ErrorCount(), 0);
  EXPECT_TRUE(full.HasIssue(EGopIssueCode::GOP_ISSUE_CROSS_OPEN_GOP_REF));
  EXPECT_EQ(full.gops[1].anchorType, openh264::gop::GOP_FRAME_OPEN_I);
  EXPECT_TRUE(full.gops[1].openGop);
  EXPECT_TRUE(full.gops[1].crossBoundaryRef);
  EXPECT_TRUE(RemapIs(*FindSrc(full, 5), {3, 4}));

  /* Cutting at the open anchor drops the cross-boundary reference source 3. */
  std::vector<SEditSegment> openCut = {SEditSegment(4, 9)};
  SReorgReport cut;
  EXPECT_EQ(reorg.ReorganizeSegments(openCut, EGopReorgPolicy::GOP_POLICY_STRICT, &cut),
            openh264::gop::GOP_REORG_ISSUES);
  EXPECT_FALSE(cut.HasIssue(EGopIssueCode::GOP_ISSUE_FIRST_FRAME_NOT_ANCHOR));
  EXPECT_TRUE(cut.HasIssue(EGopIssueCode::GOP_ISSUE_REF_FRAME_DISCARDED));

  /* Closure restores sources 0,1,3 and remaps src5's set {3,4} to {2,3}. */
  SReorgReport closure;
  EXPECT_EQ(reorg.ReorganizeSegments(openCut, EGopReorgPolicy::GOP_POLICY_REFERENCE_CLOSURE, &closure),
            openh264::gop::GOP_REORG_OK);
  EXPECT_EQ(closure.ErrorCount(), 0);
  EXPECT_TRUE(closure.HasIssue(EGopIssueCode::GOP_ISSUE_CROSS_OPEN_GOP_REF));
  EXPECT_TRUE(RemapIs(*FindSrc(closure, 5), {2, 3}));
}

TEST (GopReorg, BoundaryCrossGopSegmentConcat) {
  CGopReorganizer reorg;
  ASSERT_EQ(reorg.SetSourceFrames(LongChain(16, 4)), openh264::gop::GOP_REORG_OK);

  std::vector<SEditSegment> across = {SEditSegment(0, 4), SEditSegment(8, 12)};
  SReorgReport report;
  ASSERT_EQ(reorg.ReorganizeSegments(across, EGopReorgPolicy::GOP_POLICY_STRICT, &report),
            openh264::gop::GOP_REORG_OK);
  EXPECT_EQ(report.records.size(), 8u);
  EXPECT_EQ(report.issues.size(), 0u);
  EXPECT_EQ(report.gops.size(), 2u);
  EXPECT_EQ(report.gops[1].anchorSrc, 8);
  EXPECT_TRUE(RemapIs(*FindSrc(report, 9), {4}));

  std::vector<SEditSegment> midCut = {SEditSegment(2, 10)};
  SReorgReport bad;
  EXPECT_EQ(reorg.ReorganizeSegments(midCut, EGopReorgPolicy::GOP_POLICY_STRICT, &bad),
            openh264::gop::GOP_REORG_ISSUES);
  EXPECT_TRUE(bad.HasIssue(EGopIssueCode::GOP_ISSUE_FIRST_FRAME_NOT_ANCHOR));

  SReorgReport fixed;
  EXPECT_EQ(reorg.ReorganizeSegments(midCut, EGopReorgPolicy::GOP_POLICY_REFERENCE_CLOSURE, &fixed),
            openh264::gop::GOP_REORG_OK);
  EXPECT_EQ(fixed.ErrorCount(), 0);
}

TEST (GopReorg, PerformanceTenThousandFramesUnder500Ms) {
  const int32_t kFrames = 10000;
  CGopReorganizer reorg;
  ASSERT_EQ(reorg.SetSourceFrames(LongChain(kFrames, 50)), openh264::gop::GOP_REORG_OK);

  std::vector<SEditSegment> segments;
  for (int32_t start = 0; start < kFrames; start += 100) {
    segments.push_back(SEditSegment(start, std::min(start + 100, kFrames)));
  }

  SReorgReport report;
  auto begin = std::chrono::steady_clock::now();
  ASSERT_EQ(reorg.ReorganizeSegments(segments, EGopReorgPolicy::GOP_POLICY_STRICT, &report),
            openh264::gop::GOP_REORG_OK);
  auto end = std::chrono::steady_clock::now();
  int64_t wallUs =
      std::chrono::duration_cast<std::chrono::microseconds>(end - begin).count();

  EXPECT_EQ(report.records.size(), static_cast<size_t>(kFrames));
  EXPECT_EQ(report.gops.size(), 200u);
  EXPECT_LT(report.reorgTimeUs, 500000);
  EXPECT_LT(wallUs, 500000);
  std::printf("GopReorg perf: core=%lld us wall=%lld us for %d frames\n",
              static_cast<long long>(report.reorgTimeUs), static_cast<long long>(wallUs), kFrames);
}
