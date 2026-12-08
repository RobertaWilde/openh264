/*!
 * \file gop_reorg.cpp
 * \brief GOP structure reorganization, reference remapping and integrity check.
 *
 * See gop_reorg.h for the table contract. The hot path is a single linear pass
 * over the frame table plus one pass over the reference edges; all auxiliary
 * maps are contiguous arrays, which keeps the 10000-frame budget far below the
 * 500 ms threshold.
 */

#include "gop_reorg.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <set>
#include <unordered_set>

namespace openh264 {
namespace gop {

namespace {

const int32_t kInvalidRef = GOP_REORG_REF_INVALID;
const int32_t kMaxFrames = 100000000;

uint32_t IssueFlag(EGopIssueCode code) {
  return 1u << static_cast<uint32_t>(code);
}

std::string FormatMessage(const char* fmt, ...) {
  char buffer[256];
  va_list args;
  va_start(args, fmt);
  vsnprintf(buffer, sizeof(buffer), fmt, args);
  va_end(args);
  return std::string(buffer);
}

bool IsAnchorType(EGopFrameType type) {
  return type == GOP_FRAME_IDR || type == GOP_FRAME_OPEN_I || type == GOP_FRAME_I;
}

void AddIssue(SReorgReport* report, int32_t outFrame, int32_t srcFrame, int32_t refSrc,
              EGopIssueCode code, EGopSeverity severity, const std::string& message,
              SFrameRecord* row) {
  SIntegrityIssue issue;
  issue.outFrame = outFrame;
  issue.srcFrame = srcFrame;
  issue.refSrc = refSrc;
  issue.code = code;
  issue.severity = severity;
  issue.message = message;
  report->issues.push_back(issue);
  if (row != NULL) {
    row->issueFlags |= IssueFlag(code);
  }
}

/*! Transitive reference closure of a set of source frames. Only in-range
 *  reference indices are followed; out-of-range edges are reported later. */
std::vector<int32_t> ComputeClosure(const std::vector<SFrameDesc>& srcFrames,
                                    const std::vector<int32_t>& seedFrames) {
  std::unordered_set<int32_t> reached;
  std::vector<int32_t> queue;
  reached.reserve(seedFrames.size() * 2 + 16);
  queue.reserve(seedFrames.size() * 2 + 16);
  for (size_t i = 0; i < seedFrames.size(); ++i) {
    int32_t seed = seedFrames[i];
    if (seed >= 0 && seed < static_cast<int32_t>(srcFrames.size()) && reached.insert(seed).second) {
      queue.push_back(seed);
    }
  }
  for (size_t head = 0; head < queue.size(); ++head) {
    int32_t frame = queue[head];
    const std::vector<int32_t>& refs = srcFrames[frame].refSrc;
    for (size_t r = 0; r < refs.size(); ++r) {
      int32_t ref = refs[r];
      if (ref >= 0 && ref < static_cast<int32_t>(srcFrames.size()) && reached.insert(ref).second) {
        queue.push_back(ref);
      }
    }
  }
  std::vector<int32_t> closure(reached.begin(), reached.end());
  std::sort(closure.begin(), closure.end());
  return closure;
}

/*! Apply the edit policy to a raw plan order. The raw order is expected to be a
 *  concatenation of contiguous source ranges (segment cuts), but the run logic
 *  also tolerates arbitrary explicit orders. */
std::vector<int32_t> ApplyPolicy(const std::vector<SFrameDesc>& srcFrames,
                                const std::vector<int32_t>& rawOrder,
                                EGopReorgPolicy policy) {
  const int32_t frameCount = static_cast<int32_t>(srcFrames.size());
  if (policy == GOP_POLICY_STRICT) {
    return rawOrder;
  }

  std::unordered_set<int32_t> planSet;
  planSet.reserve(rawOrder.size() * 2 + 16);
  for (size_t i = 0; i < rawOrder.size(); ++i) {
    planSet.insert(rawOrder[i]);
  }

  std::vector<int32_t> closure = ComputeClosure(srcFrames, rawOrder);
  std::unordered_set<int32_t> addedSet;
  addedSet.reserve(closure.size() * 2 + 16);
  for (size_t i = 0; i < closure.size(); ++i) {
    if (planSet.find(closure[i]) == planSet.end()) {
      addedSet.insert(closure[i]);
    }
  }

  std::vector<int32_t> result;
  result.reserve(rawOrder.size() + addedSet.size());
  std::unordered_set<int32_t> insertedAdded;
  insertedAdded.reserve(addedSet.size() * 2 + 16);

  /* Split the plan into maximal runs of consecutive source ordinals. Each run
   *  behaves like one contiguous clip segment. */
  size_t runStart = 0;
  while (runStart < rawOrder.size()) {
    size_t runEnd = runStart + 1;
    while (runEnd < rawOrder.size() && rawOrder[runEnd] == rawOrder[runEnd - 1] + 1) {
      ++runEnd;
    }

    if (policy == GOP_POLICY_SNAP_TO_ANCHOR) {
      int32_t begin = rawOrder[runStart];
      int32_t anchor = -1;
      for (int32_t candidate = begin; candidate >= 0; --candidate) {
        if (IsAnchorType(srcFrames[candidate].type)) {
          anchor = candidate;
          break;
        }
      }
      if (anchor >= 0 && anchor < begin) {
        for (int32_t frame = anchor; frame < begin; ++frame) {
          result.push_back(frame);
        }
      }
    } else if (policy == GOP_POLICY_REFERENCE_CLOSURE) {
      std::vector<int32_t> runSeeds(rawOrder.begin() + runStart, rawOrder.begin() + runEnd);
      std::vector<int32_t> runClosure = ComputeClosure(srcFrames, runSeeds);
      std::vector<int32_t> prefix;
      for (size_t i = 0; i < runClosure.size(); ++i) {
        int32_t frame = runClosure[i];
        if (addedSet.find(frame) != addedSet.end() && insertedAdded.insert(frame).second) {
          prefix.push_back(frame);
        }
      }
      std::sort(prefix.begin(), prefix.end());
      for (size_t i = 0; i < prefix.size(); ++i) {
        result.push_back(prefix[i]);
      }
    }

    for (size_t i = runStart; i < runEnd; ++i) {
      result.push_back(rawOrder[i]);
    }
    runStart = runEnd;
  }

  if (policy == GOP_POLICY_REFERENCE_CLOSURE) {
    /* Safety net: emit closure frames that no run prefix claimed. */
    for (size_t i = 0; i < closure.size(); ++i) {
      int32_t frame = closure[i];
      if (addedSet.find(frame) != addedSet.end() && insertedAdded.insert(frame).second) {
        result.push_back(frame);
      }
    }
  }
  (void)frameCount;
  return result;
}

/*! Memoized reachability of a chain root (a frame with no reference edges). */
bool ChainReachesRoot(const std::vector<SFrameRecord>& records, int32_t outFrame,
                      std::vector<int32_t>* state) {
  /* state: 0 = unvisited, 1 = visiting, 2 = ok, 3 = broken */
  int32_t& nodeState = (*state)[outFrame];
  if (nodeState == 2) {
    return true;
  }
  if (nodeState == 3) {
    return false;
  }
  if (nodeState == 1) {
    /* Cycle: cannot reach a root. */
    nodeState = 3;
    return false;
  }

  const SFrameRecord& record = records[outFrame];
  if (record.refSrc.empty()) {
    nodeState = 2;
    return true;
  }
  nodeState = 1;
  for (size_t i = 0; i < record.remappedRef.size(); ++i) {
    int32_t remapped = record.remappedRef[i];
    if (remapped == kInvalidRef || remapped < 0 ||
        remapped >= static_cast<int32_t>(records.size())) {
      nodeState = 3;
      return false;
    }
    if (!ChainReachesRoot(records, remapped, state)) {
      nodeState = 3;
      return false;
    }
  }
  nodeState = 2;
  return true;
}

EGopReorgStatus BuildReport(const std::vector<SFrameDesc>& srcFrames,
                           const std::vector<int32_t>& planOrder,
                           SReorgReport* report) {
  const int32_t srcCount = static_cast<int32_t>(srcFrames.size());
  const int32_t outCount = static_cast<int32_t>(planOrder.size());

  report->srcFrameCount = srcCount;
  report->records.reserve(outCount);

  std::vector<int32_t> srcToOut(srcCount, kInvalidRef);
  std::vector<int32_t> occurrence(srcCount, 0);
  for (int32_t out = 0; out < outCount; ++out) {
    int32_t src = planOrder[out];
    if (src < 0 || src >= srcCount) {
      return GOP_REORG_INVALID_ARG;
    }
    ++occurrence[src];
    if (srcToOut[src] == kInvalidRef) {
      srcToOut[src] = out;
    }
  }

  for (int32_t out = 0; out < outCount; ++out) {
    const int32_t src = planOrder[out];
    const SFrameDesc& desc = srcFrames[src];

    SFrameRecord row;
    row.outFrame = out;
    row.srcFrame = src;
    row.type = desc.type;
    row.poc = desc.poc;
    row.refSrc = desc.refSrc;
    row.remappedRef.resize(desc.refSrc.size(), kInvalidRef);

    if (occurrence[src] > 1 && srcToOut[src] != out) {
      AddIssue(report, out, src, -1, GOP_ISSUE_DUPLICATE_OUTPUT_FRAME, GOP_SEVERITY_ERROR,
               FormatMessage("source frame %d appears multiple times in the reorganization plan", src),
               &row);
    }

    if (desc.type == GOP_FRAME_IDR && !desc.refSrc.empty()) {
      AddIssue(report, out, src, -1, GOP_ISSUE_IDR_WITH_REFERENCES, GOP_SEVERITY_ERROR,
               FormatMessage("IDR frame %d carries %u reference(s); an IDR must reset the reference chain",
                              src, static_cast<unsigned>(desc.refSrc.size())),
               &row);
    }

    for (size_t r = 0; r < desc.refSrc.size(); ++r) {
      int32_t refSrc = desc.refSrc[r];
      if (refSrc < 0 || refSrc >= srcCount) {
        row.remappedRef[r] = kInvalidRef;
        AddIssue(report, out, src, refSrc, GOP_ISSUE_REF_INDEX_OUT_OF_RANGE, GOP_SEVERITY_ERROR,
                 FormatMessage("frame %d references source index %d outside the frame table [0,%d)",
                              src, refSrc, srcCount),
                 &row);
        continue;
      }

      int32_t remapped = srcToOut[refSrc];
      row.remappedRef[r] = remapped;
      if (remapped == kInvalidRef) {
        AddIssue(report, out, src, refSrc, GOP_ISSUE_REF_FRAME_DISCARDED, GOP_SEVERITY_ERROR,
                 FormatMessage("frame %d references source frame %d which is deleted or absent after reorganization",
                              src, refSrc),
                 &row);
        continue;
      }

      if (remapped >= out) {
        AddIssue(report, out, src, refSrc, GOP_ISSUE_REF_ORDER_VIOLATION, GOP_SEVERITY_ERROR,
                 FormatMessage("frame %d (output %d) references frame %d remapped to output %d, which is not decoded first",
                              src, out, refSrc, remapped),
                 &row);
      }
    }

    report->records.push_back(row);
  }

  if (outCount > 0 && !IsAnchorType(report->records[0].type)) {
    SFrameRecord& firstRow = report->records[0];
    AddIssue(report, 0, firstRow.srcFrame, -1, GOP_ISSUE_FIRST_FRAME_NOT_ANCHOR,
             GOP_SEVERITY_ERROR,
             FormatMessage("reorganized stream starts with %s frame %d; the first frame must be an IDR/I keyframe",
                           CGopReorganizer::FrameTypeName(firstRow.type), firstRow.srcFrame),
             &firstRow);
  }

  /* GOP segmentation of the reorganized sequence: every intra anchor starts a
   *  GOP; IDR anchors are closed, non-IDR I anchors are open. */
  std::vector<int32_t> gopIdOfOut(outCount, -1);
  for (int32_t out = 0; out < outCount; ++out) {
    SFrameRecord& row = report->records[out];
    bool startsGop = (out == 0) || IsAnchorType(row.type);
    if (startsGop) {
      SGopInfo gop;
      gop.gopId = static_cast<int32_t>(report->gops.size());
      gop.firstOut = out;
      gop.lastOut = out;
      if (IsAnchorType(row.type)) {
        gop.anchorOut = out;
        gop.anchorSrc = row.srcFrame;
        gop.anchorType = row.type;
        gop.openGop = (row.type == GOP_FRAME_OPEN_I);
      }
      report->gops.push_back(gop);
    }
    int32_t gopId = static_cast<int32_t>(report->gops.size()) - 1;
    gopIdOfOut[out] = gopId;
    row.gopId = gopId;
    row.anchorOut = report->gops[gopId].anchorOut;

    SGopInfo& gop = report->gops[gopId];
    gop.lastOut = out;
  }

  /* Cross-boundary reference analysis. */
  for (int32_t out = 0; out < outCount; ++out) {
    const SFrameRecord& row = report->records[out];
    int32_t ownGop = gopIdOfOut[out];
    for (size_t r = 0; r < row.remappedRef.size(); ++r) {
      int32_t remapped = row.remappedRef[r];
      if (remapped < 0 || remapped >= outCount) {
        continue;
      }
      int32_t refGop = gopIdOfOut[remapped];
      if (refGop == ownGop) {
        continue;
      }
      SGopInfo& gop = report->gops[ownGop];
      gop.crossBoundaryRef = true;
      int32_t refSrc = row.refSrc[r];
      if (gop.anchorType == GOP_FRAME_IDR) {
        AddIssue(report, out, row.srcFrame, refSrc, GOP_ISSUE_CROSS_CLOSED_GOP_REF,
                 GOP_SEVERITY_ERROR,
                 FormatMessage("frame %d crosses closed IDR GOP boundary: reference %d -> output %d belongs to GOP %d",
                               row.srcFrame, refSrc, remapped, refGop),
                 &report->records[out]);
      } else {
        AddIssue(report, out, row.srcFrame, refSrc, GOP_ISSUE_CROSS_OPEN_GOP_REF,
                 GOP_SEVERITY_WARNING,
                 FormatMessage("frame %d references across an open GOP boundary: source %d -> output %d (GOP %d)",
                               row.srcFrame, refSrc, remapped, refGop),
                 &report->records[out]);
      }
    }
  }

  /* Transitive chain integrity: every kept frame must trace back to an anchor
   *  with an empty reference set. */
  std::vector<int32_t> chainState(outCount, 0);
  for (int32_t out = 0; out < outCount; ++out) {
    if (ChainReachesRoot(report->records, out, &chainState)) {
      continue;
    }
    SFrameRecord& row = report->records[out];
    bool alreadyFlagged = (row.issueFlags & IssueFlag(GOP_ISSUE_CHAIN_ROOT_MISSING)) != 0;
    if (!alreadyFlagged) {
      AddIssue(report, out, row.srcFrame, -1, GOP_ISSUE_CHAIN_ROOT_MISSING, GOP_SEVERITY_ERROR,
               FormatMessage("reference chain of frame %d (output %d) does not reach an intra keyframe",
                            row.srcFrame, out),
               &row);
    }
  }

  int32_t errorCount = 0;
  for (size_t i = 0; i < report->issues.size(); ++i) {
    if (report->issues[i].severity == GOP_SEVERITY_ERROR) {
      ++errorCount;
    }
  }
  report->status = (errorCount == 0) ? GOP_REORG_OK : GOP_REORG_ISSUES;
  return report->status;
}

} // namespace

int32_t SReorgReport::ErrorCount() const {
  int32_t count = 0;
  for (size_t i = 0; i < issues.size(); ++i) {
    if (issues[i].severity == GOP_SEVERITY_ERROR) {
      ++count;
    }
  }
  return count;
}

int32_t SReorgReport::WarningCount() const {
  int32_t count = 0;
  for (size_t i = 0; i < issues.size(); ++i) {
    if (issues[i].severity == GOP_SEVERITY_WARNING) {
      ++count;
    }
  }
  return count;
}

bool SReorgReport::HasIssue(EGopIssueCode code) const {
  for (size_t i = 0; i < issues.size(); ++i) {
    if (issues[i].code == code) {
      return true;
    }
  }
  return false;
}

CGopReorganizer::CGopReorganizer() {}

EGopReorgStatus CGopReorganizer::SetSourceFrames(const SFrameDesc* frames, int32_t frameCount) {
  m_srcFrames.clear();
  if (frameCount < 0 || frameCount > kMaxFrames || (frameCount > 0 && frames == NULL)) {
    return GOP_REORG_INVALID_ARG;
  }
  m_srcFrames.resize(frameCount);
  for (int32_t i = 0; i < frameCount; ++i) {
    const SFrameDesc& input = frames[i];
    if (input.refSrc.empty() == false) {
      for (size_t r = 0; r < input.refSrc.size(); ++r) {
        if (input.refSrc[r] < 0) {
          return GOP_REORG_INVALID_ARG;
        }
      }
    }
    m_srcFrames[i] = input;
    m_srcFrames[i].srcIndex = i;
  }
  return GOP_REORG_OK;
}

EGopReorgStatus CGopReorganizer::SetSourceFrames(const std::vector<SFrameDesc>& frames) {
  if (frames.size() > static_cast<size_t>(kMaxFrames)) {
    return GOP_REORG_INVALID_ARG;
  }
  return SetSourceFrames(frames.empty() ? NULL : &frames[0], static_cast<int32_t>(frames.size()));
}

EGopReorgStatus CGopReorganizer::ReorganizeOrder(const int32_t* outputSrcOrder, int32_t outputCount,
                                                EGopReorgPolicy policy, SReorgReport* report) const {
  if (report == NULL || m_srcFrames.empty() || outputCount < 0 ||
      (outputCount > 0 && outputSrcOrder == NULL)) {
    return GOP_REORG_INVALID_ARG;
  }
  if (policy < GOP_POLICY_STRICT || policy > GOP_POLICY_SNAP_TO_ANCHOR) {
    return GOP_REORG_INVALID_ARG;
  }
  for (int32_t i = 0; i < outputCount; ++i) {
    if (outputSrcOrder[i] < 0 || outputSrcOrder[i] >= static_cast<int32_t>(m_srcFrames.size())) {
      return GOP_REORG_INVALID_ARG;
    }
  }

  *report = SReorgReport();
  std::chrono::steady_clock::time_point begin = std::chrono::steady_clock::now();

  std::vector<int32_t> rawOrder(outputSrcOrder, outputSrcOrder + outputCount);
  std::vector<int32_t> order = ApplyPolicy(m_srcFrames, rawOrder, policy);
  EGopReorgStatus status = BuildReport(m_srcFrames, order, report);

  std::chrono::steady_clock::time_point end = std::chrono::steady_clock::now();
  report->reorgTimeUs =
      std::chrono::duration_cast<std::chrono::microseconds>(end - begin).count();
  return status;
}

EGopReorgStatus CGopReorganizer::ReorganizeSegments(const SEditSegment* segments, int32_t segmentCount,
                                                   EGopReorgPolicy policy, SReorgReport* report) const {
  if (report == NULL || m_srcFrames.empty() || segmentCount < 0 ||
      (segmentCount > 0 && segments == NULL)) {
    return GOP_REORG_INVALID_ARG;
  }
  if (policy < GOP_POLICY_STRICT || policy > GOP_POLICY_SNAP_TO_ANCHOR) {
    return GOP_REORG_INVALID_ARG;
  }
  const int32_t srcCount = static_cast<int32_t>(m_srcFrames.size());
  std::vector<int32_t> rawOrder;
  int64_t plannedFrames = 0;
  for (int32_t s = 0; s < segmentCount; ++s) {
    if (segments[s].begin < 0 || segments[s].end < segments[s].begin || segments[s].end > srcCount) {
      return GOP_REORG_INVALID_ARG;
    }
    plannedFrames += segments[s].end - segments[s].begin;
  }
  if (plannedFrames > kMaxFrames * 4) {
    return GOP_REORG_INVALID_ARG;
  }
  rawOrder.reserve(static_cast<size_t>(plannedFrames));
  for (int32_t s = 0; s < segmentCount; ++s) {
    for (int32_t frame = segments[s].begin; frame < segments[s].end; ++frame) {
      rawOrder.push_back(frame);
    }
  }
  return ReorganizeOrder(rawOrder.empty() ? NULL : &rawOrder[0],
                         static_cast<int32_t>(rawOrder.size()), policy, report);
}

EGopReorgStatus CGopReorganizer::ReorganizeSegments(const std::vector<SEditSegment>& segments,
                                                   EGopReorgPolicy policy, SReorgReport* report) const {
  return ReorganizeSegments(segments.empty() ? NULL : &segments[0],
                            static_cast<int32_t>(segments.size()), policy, report);
}

const char* CGopReorganizer::FrameTypeName(EGopFrameType type) {
  switch (type) {
    case GOP_FRAME_IDR:
      return "IDR";
    case GOP_FRAME_OPEN_I:
      return "OPEN_I";
    case GOP_FRAME_I:
      return "I";
    case GOP_FRAME_P:
      return "P";
    case GOP_FRAME_B:
      return "B";
    default:
      return "UNKNOWN";
  }
}

const char* CGopReorganizer::IssueCodeName(EGopIssueCode code) {
  switch (code) {
    case GOP_ISSUE_REF_INDEX_OUT_OF_RANGE:
      return "REF_INDEX_OUT_OF_RANGE";
    case GOP_ISSUE_REF_FRAME_DISCARDED:
      return "REF_FRAME_DISCARDED";
    case GOP_ISSUE_REF_ORDER_VIOLATION:
      return "REF_ORDER_VIOLATION";
    case GOP_ISSUE_FIRST_FRAME_NOT_ANCHOR:
      return "FIRST_FRAME_NOT_ANCHOR";
    case GOP_ISSUE_IDR_WITH_REFERENCES:
      return "IDR_WITH_REFERENCES";
    case GOP_ISSUE_DUPLICATE_OUTPUT_FRAME:
      return "DUPLICATE_OUTPUT_FRAME";
    case GOP_ISSUE_CROSS_OPEN_GOP_REF:
      return "CROSS_OPEN_GOP_REF";
    case GOP_ISSUE_CHAIN_ROOT_MISSING:
      return "CHAIN_ROOT_MISSING";
    case GOP_ISSUE_POC_ORDER_REGRESSION:
      return "POC_ORDER_REGRESSION";
    case GOP_ISSUE_CROSS_CLOSED_GOP_REF:
      return "CROSS_CLOSED_GOP_REF";
    default:
      return "NONE";
  }
}

namespace {

void FormatIndexList(char* buffer, size_t bufferSize, const int32_t* values, int32_t count) {
  size_t used = 0;
  buffer[0] = '\0';
  if (count <= 0) {
    snprintf(buffer, bufferSize, "-");
    return;
  }
  used += static_cast<size_t>(snprintf(buffer + used, bufferSize - used, "["));
  for (int32_t i = 0; i < count; ++i) {
    if (used >= bufferSize) {
      break;
    }
    used += static_cast<size_t>(snprintf(buffer + used, bufferSize - used, "%s%d", i == 0 ? "" : ",",
                                        values[i]));
  }
  if (used < bufferSize) {
    snprintf(buffer + used, bufferSize - used, "]");
  }
}

} // namespace

void CGopReorganizer::DumpTable(const SReorgReport& report, FILE* file) {
  FILE* out = (file != NULL) ? file : stdout;
  fprintf(out, "\n=== GOP reorganization table: %d source frames -> %zu output frames; status=%s; %lld us ===\n",
          report.srcFrameCount, report.records.size(),
          report.status == GOP_REORG_OK ? "OK" : report.status == GOP_REORG_ISSUES ? "ISSUES" : "INVALID_ARG",
          static_cast<long long>(report.reorgTimeUs));
  fprintf(out, "%-6s %-6s %-9s %-4s %-22s %-22s %s\n", "frame", "src", "type", "gop",
          "ref_set(src)", "remapped(out)", "issue_flags");
  for (size_t i = 0; i < report.records.size(); ++i) {
    const SFrameRecord& row = report.records[i];
    char refList[256];
    char remapList[256];
    FormatIndexList(refList, sizeof(refList),
                    row.refSrc.empty() ? NULL : &row.refSrc[0],
                    static_cast<int32_t>(row.refSrc.size()));
    FormatIndexList(remapList, sizeof(remapList),
                    row.remappedRef.empty() ? NULL : &row.remappedRef[0],
                    static_cast<int32_t>(row.remappedRef.size()));
    fprintf(out, "%-6d %-6d %-9s %-4d %-22s %-22s 0x%08x\n", row.outFrame, row.srcFrame,
            FrameTypeName(row.type), row.gopId, refList, remapList, row.issueFlags);
  }

  if (!report.gops.empty()) {
    fprintf(out, "\nGOP segmentation (%zu):\n", report.gops.size());
    for (size_t i = 0; i < report.gops.size(); ++i) {
      const SGopInfo& gop = report.gops[i];
      fprintf(out, "  gop=%d anchor(out=%d,src=%d,%s) rows=[%d,%d] open=%d "
                  "crossRef=%d\n",
              gop.gopId, gop.anchorOut, gop.anchorSrc, FrameTypeName(gop.anchorType),
              gop.firstOut, gop.lastOut, gop.openGop ? 1 : 0, gop.crossBoundaryRef ? 1 : 0);
    }
  }

  if (!report.issues.empty()) {
    fprintf(out, "\nIntegrity issues (%zu, %d error(s), %d warning(s)):\n", report.issues.size(),
            report.ErrorCount(), report.WarningCount());
    for (size_t i = 0; i < report.issues.size(); ++i) {
      const SIntegrityIssue& issue = report.issues[i];
      fprintf(out, "  [%s] out=%d src=%d ref=%d %s: %s\n",
              issue.severity == GOP_SEVERITY_ERROR ? "ERROR" : "warn ", issue.outFrame,
              issue.srcFrame, issue.refSrc, IssueCodeName(issue.code), issue.message.c_str());
    }
  } else {
    fprintf(out, "\nReference integrity check passed: all chains resolve to an anchor.\n");
  }
  fprintf(out, "\n");
}

} // namespace gop
} // namespace openh264

/* ----------------------------------------------------------------------- */
/* C ABI wrappers                                                          */
/* ----------------------------------------------------------------------- */

namespace {

void FormatCIndexList(char* buffer, size_t bufferSize, const int32_t* values, int32_t count) {
  size_t used = 0;
  buffer[0] = '\0';
  if (count <= 0 || values == NULL) {
    snprintf(buffer, bufferSize, "-");
    return;
  }
  used += static_cast<size_t>(snprintf(buffer + used, bufferSize - used, "["));
  for (int32_t i = 0; i < count; ++i) {
    if (used >= bufferSize) {
      break;
    }
    used += static_cast<size_t>(snprintf(buffer + used, bufferSize - used, "%s%d",
                                        i == 0 ? "" : ",", values[i]));
  }
  if (used < bufferSize) {
    snprintf(buffer + used, bufferSize - used, "]");
  }
}

using openh264::gop::CGopReorganizer;
using openh264::gop::EGopReorgPolicy;
using openh264::gop::EGopReorgStatus;
using openh264::gop::SFrameDesc;
using openh264::gop::SReorgReport;
using openh264::gop::SEditSegment;

GopReorgResult* FlattenReport(const SReorgReport& report) {
  GopReorgResult* result = static_cast<GopReorgResult*>(calloc(1, sizeof(GopReorgResult)));
  if (result == NULL) {
    return NULL;
  }
  result->eStatus = static_cast<int32_t>(report.status);
  result->iSrcFrameCount = report.srcFrameCount;
  result->iOutFrameCount = static_cast<int32_t>(report.records.size());
  result->iReorgUs = report.reorgTimeUs;

  if (result->iOutFrameCount > 0) {
    result->pRecords =
        static_cast<GopReorgRecord*>(calloc(static_cast<size_t>(result->iOutFrameCount),
                                            sizeof(GopReorgRecord)));
    if (result->pRecords == NULL) {
      GopReorg_FreeResult(result);
      return NULL;
    }
    for (int32_t i = 0; i < result->iOutFrameCount; ++i) {
      const openh264::gop::SFrameRecord& row = report.records[i];
      GopReorgRecord& dst = result->pRecords[i];
      dst.iOutFrame = row.outFrame;
      dst.iSrcFrame = row.srcFrame;
      dst.eType = static_cast<int32_t>(row.type);
      dst.iPoc = row.poc;
      dst.iGopId = row.gopId;
      dst.iAnchorOut = row.anchorOut;
      dst.uiIssueFlags = row.issueFlags;
      dst.iRefCount = static_cast<int32_t>(row.refSrc.size());
      dst.iRemappedCount = static_cast<int32_t>(row.remappedRef.size());
      if (dst.iRefCount > 0) {
        dst.pRefSrc = static_cast<int32_t*>(malloc(static_cast<size_t>(dst.iRefCount) * sizeof(int32_t)));
        if (dst.pRefSrc == NULL) {
          GopReorg_FreeResult(result);
          return NULL;
        }
        memcpy(dst.pRefSrc, &row.refSrc[0], static_cast<size_t>(dst.iRefCount) * sizeof(int32_t));
      }
      if (dst.iRemappedCount > 0) {
        dst.pRemappedRef =
            static_cast<int32_t*>(malloc(static_cast<size_t>(dst.iRemappedCount) * sizeof(int32_t)));
        if (dst.pRemappedRef == NULL) {
          GopReorg_FreeResult(result);
          return NULL;
        }
        memcpy(dst.pRemappedRef, &row.remappedRef[0],
               static_cast<size_t>(dst.iRemappedCount) * sizeof(int32_t));
      }
    }
  }

  result->iIssueCount = static_cast<int32_t>(report.issues.size());
  if (result->iIssueCount > 0) {
    result->pIssues =
        static_cast<GopReorgIssue*>(calloc(static_cast<size_t>(result->iIssueCount), sizeof(GopReorgIssue)));
    if (result->pIssues == NULL) {
      GopReorg_FreeResult(result);
      return NULL;
    }
    for (int32_t i = 0; i < result->iIssueCount; ++i) {
      const openh264::gop::SIntegrityIssue& srcIssue = report.issues[i];
      GopReorgIssue& dst = result->pIssues[i];
      dst.iOutFrame = srcIssue.outFrame;
      dst.iSrcFrame = srcIssue.srcFrame;
      dst.iRefSrc = srcIssue.refSrc;
      dst.eCode = static_cast<int32_t>(srcIssue.code);
      dst.eSeverity = static_cast<int32_t>(srcIssue.severity);
      snprintf(dst.szMessage, sizeof(dst.szMessage), "%s", srcIssue.message.c_str());
    }
  }

  result->iGopCount = static_cast<int32_t>(report.gops.size());
  if (result->iGopCount > 0) {
    result->pGops =
        static_cast<GopReorgGop*>(calloc(static_cast<size_t>(result->iGopCount), sizeof(GopReorgGop)));
    if (result->pGops == NULL) {
      GopReorg_FreeResult(result);
      return NULL;
    }
    for (int32_t i = 0; i < result->iGopCount; ++i) {
      const openh264::gop::SGopInfo& srcGop = report.gops[i];
      GopReorgGop& dst = result->pGops[i];
      dst.iGopId = srcGop.gopId;
      dst.iAnchorOut = srcGop.anchorOut;
      dst.iAnchorSrc = srcGop.anchorSrc;
      dst.eAnchorType = static_cast<int32_t>(srcGop.anchorType);
      dst.iFirstOut = srcGop.firstOut;
      dst.iLastOut = srcGop.lastOut;
      dst.bOpenGop = srcGop.openGop ? 1 : 0;
      dst.bCrossBoundaryRef = srcGop.crossBoundaryRef ? 1 : 0;
    }
  }

  return result;
}

int BuildSourceFrames(const GopReorgFrameDesc* pSrc, int32_t iSrcCount,
                      std::vector<SFrameDesc>* srcFrames) {
  if (pSrc == NULL || iSrcCount <= 0) {
    return -1;
  }
  srcFrames->resize(static_cast<size_t>(iSrcCount));
  for (int32_t i = 0; i < iSrcCount; ++i) {
    const GopReorgFrameDesc& desc = pSrc[i];
    if (desc.iRefCount < 0 || (desc.iRefCount > 0 && desc.pRefSrc == NULL)) {
      return -1;
    }
    SFrameDesc& frame = (*srcFrames)[i];
    frame.srcIndex = i;
    frame.type = static_cast<openh264::gop::EGopFrameType>(desc.eType);
    frame.poc = desc.iPoc;
    frame.isReference = (desc.bIsReference != 0);
    frame.refSrc.reserve(static_cast<size_t>(desc.iRefCount));
    for (int32_t r = 0; r < desc.iRefCount; ++r) {
      if (desc.pRefSrc[r] < 0) {
        return -1;
      }
      frame.refSrc.push_back(desc.pRefSrc[r]);
    }
  }
  return 0;
}

} // namespace

extern "C" int GopReorg_ReorganizeOrder(const GopReorgFrameDesc* pSrc, int32_t iSrcCount,
                                        const int32_t* pOrder, int32_t iOutCount,
                                        int32_t ePolicy, GopReorgResult** ppResult) {
  if (ppResult == NULL) {
    return -1;
  }
  *ppResult = NULL;
  if (iOutCount < 0 || (iOutCount > 0 && pOrder == NULL) || ePolicy < 0 || ePolicy > 2) {
    return -1;
  }
  std::vector<SFrameDesc> srcFrames;
  if (BuildSourceFrames(pSrc, iSrcCount, &srcFrames) != 0) {
    return -1;
  }
  CGopReorganizer reorganizer;
  if (reorganizer.SetSourceFrames(srcFrames) != openh264::gop::GOP_REORG_OK) {
    return -1;
  }
  SReorgReport report;
  EGopReorgStatus status = reorganizer.ReorganizeOrder(
      pOrder, iOutCount, static_cast<EGopReorgPolicy>(ePolicy), &report);
  if (status == openh264::gop::GOP_REORG_INVALID_ARG) {
    return -1;
  }
  GopReorgResult* result = FlattenReport(report);
  if (result == NULL) {
    return -1;
  }
  *ppResult = result;
  return 0;
}

extern "C" int GopReorg_ReorganizeSegments(const GopReorgFrameDesc* pSrc, int32_t iSrcCount,
                                           const GopReorgSegment* pSegments, int32_t iSegCount,
                                           int32_t ePolicy, GopReorgResult** ppResult) {
  if (ppResult == NULL) {
    return -1;
  }
  *ppResult = NULL;
  if (iSegCount < 0 || (iSegCount > 0 && pSegments == NULL) || ePolicy < 0 || ePolicy > 2) {
    return -1;
  }
  std::vector<SFrameDesc> srcFrames;
  if (BuildSourceFrames(pSrc, iSrcCount, &srcFrames) != 0) {
    return -1;
  }
  std::vector<SEditSegment> segments;
  segments.reserve(static_cast<size_t>(iSegCount));
  for (int32_t i = 0; i < iSegCount; ++i) {
    if (pSegments[i].iBegin < 0 || pSegments[i].iEnd < pSegments[i].iBegin ||
        pSegments[i].iEnd > iSrcCount) {
      return -1;
    }
    segments.push_back(SEditSegment(pSegments[i].iBegin, pSegments[i].iEnd));
  }
  CGopReorganizer reorganizer;
  if (reorganizer.SetSourceFrames(srcFrames) != openh264::gop::GOP_REORG_OK) {
    return -1;
  }
  SReorgReport report;
  EGopReorgStatus status = reorganizer.ReorganizeSegments(
      segments, static_cast<EGopReorgPolicy>(ePolicy), &report);
  if (status == openh264::gop::GOP_REORG_INVALID_ARG) {
    return -1;
  }
  GopReorgResult* result = FlattenReport(report);
  if (result == NULL) {
    return -1;
  }
  *ppResult = result;
  return 0;
}

extern "C" void GopReorg_FreeResult(GopReorgResult* pResult) {
  if (pResult == NULL) {
    return;
  }
  if (pResult->pRecords != NULL) {
    for (int32_t i = 0; i < pResult->iOutFrameCount; ++i) {
      free(pResult->pRecords[i].pRefSrc);
      free(pResult->pRecords[i].pRemappedRef);
    }
    free(pResult->pRecords);
  }
  free(pResult->pIssues);
  free(pResult->pGops);
  free(pResult);
}

extern "C" const char* GopReorg_FrameTypeName(int32_t eType) {
  return CGopReorganizer::FrameTypeName(static_cast<openh264::gop::EGopFrameType>(eType));
}

extern "C" const char* GopReorg_IssueCodeName(int32_t eCode) {
  return CGopReorganizer::IssueCodeName(static_cast<openh264::gop::EGopIssueCode>(eCode));
}

extern "C" void GopReorg_DumpTable(const GopReorgResult* pResult, FILE* pFile) {
  if (pResult == NULL) {
    return;
  }
  FILE* out = (pFile != NULL) ? pFile : stdout;
  fprintf(out, "\n=== GOP reorganization table (C ABI): %d source -> %d output; status=%d; %lld us ===\n",
          pResult->iSrcFrameCount, pResult->iOutFrameCount, pResult->eStatus,
          static_cast<long long>(pResult->iReorgUs));
  fprintf(out, "%-6s %-6s %-9s %-4s %-22s %-22s %s\n", "frame", "src", "type", "gop",
          "ref_set(src)", "remapped(out)", "flags");
  for (int32_t i = 0; i < pResult->iOutFrameCount; ++i) {
    const GopReorgRecord& row = pResult->pRecords[i];
    char refList[256];
    char remapList[256];
    FormatCIndexList(refList, sizeof(refList), row.pRefSrc, row.iRefCount);
    FormatCIndexList(remapList, sizeof(remapList), row.pRemappedRef, row.iRemappedCount);
    fprintf(out, "%-6d %-6d %-9s %-4d %-22s %-22s 0x%08x\n", row.iOutFrame, row.iSrcFrame,
            GopReorg_FrameTypeName(row.eType), row.iGopId, refList, remapList, row.uiIssueFlags);
  }
  for (int32_t i = 0; i < pResult->iIssueCount; ++i) {
    const GopReorgIssue& issue = pResult->pIssues[i];
    fprintf(out, "  [%s] out=%d src=%d ref=%d %s: %s\n",
            issue.eSeverity == 1 ? "ERROR" : "warn ", issue.iOutFrame, issue.iSrcFrame,
            issue.iRefSrc, GopReorg_IssueCodeName(issue.eCode), issue.szMessage);
  }
  fprintf(out, "\n");
}
