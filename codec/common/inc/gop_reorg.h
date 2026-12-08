/*!
 * \file gop_reorg.h
 * \brief GOP structure reorganization and reference integrity validation.
 *
 * Editing a compressed H.264 stream means cutting and concatenating clips at
 * GOP boundaries. The reference chain of every kept frame is described by the
 * mandatory table below:
 *
 *   frame (output position) | frame type | reference frame set (source ids)
 *                           | reorganized references (output ids)
 *
 * During reorganization every source reference index is remapped through a
 * source->output position map. References whose source frame was deleted or is
 * absent from the new sequence become GOP_REF_INVALID and are reported by the
 * integrity validator. The same report carries GOP segmentation (closed IDR
 * GOPs and open GOPs anchored by a non-IDR I frame) and per-issue locations so
 * an editor can either reject the cut or apply reference-closure / keyframe-snap
 * policies before muxing or rewriting slice headers.
 *
 * The module is independent of the bitstream parser: the caller supplies frame
 * descriptors (frame type plus the reference frame set, for example extracted
 * from slice headers or from the demuxer). All analysis is O(n + e) where n is
 * the frame count and e the number of reference edges, so 10000 frames are
 * reorganized well inside the 500 ms budget.
 */

#ifndef OPENH264_GOP_REORG_H__
#define OPENH264_GOP_REORG_H__

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>

#ifdef __cplusplus
#include <vector>
#include <string>
#include <initializer_list>

namespace openh264 {
namespace gop {
#endif

/* Remapped reference value meaning the referenced source frame is not present
 * in the reorganized sequence (deleted, out of range or dropped). */
#define GOP_REORG_REF_INVALID (-1)

/* Maximum number of distinct reference frames tracked per frame. H.264 allows
 * up to 16 reference pictures in the DPB; 32 leaves room for both lists. */
#define GOP_REORG_MAX_REFS_PER_FRAME 32

/*! Frame role inside the GOP structure. The values match the H.264 NAL/slice
 *  classification used by codec/common/inc/wels_common_defs.h. */
typedef enum EGopFrameType {
  GOP_FRAME_UNKNOWN = 0, /*!< type could not be determined */
  GOP_FRAME_IDR = 1,     /*!< NAL unit type 5: IDR keyframe, closed GOP anchor, no references */
  GOP_FRAME_OPEN_I = 2,  /*!< non-IDR I slice used as an open-GOP anchor (NAL type 1, slice_type I) */
  GOP_FRAME_I = 3,       /*!< other intra frame / ordinary keyframe */
  GOP_FRAME_P = 4,       /*!< P slice, forward predicted */
  GOP_FRAME_B = 5        /*!< B slice, bi-predicted */
} EGopFrameType;

/*! Integrity problem codes. Bit flag 1u << (code) is stored per table row. */
typedef enum EGopIssueCode {
  GOP_ISSUE_NONE = 0,
  GOP_ISSUE_REF_INDEX_OUT_OF_RANGE = 1, /*!< reference source index outside the source table */
  GOP_ISSUE_REF_FRAME_DISCARDED = 2,     /*!< referenced source frame removed by the edit */
  GOP_ISSUE_REF_ORDER_VIOLATION = 3,     /*!< remapped reference is not decoded before the frame */
  GOP_ISSUE_FIRST_FRAME_NOT_ANCHOR = 4,  /*!< output starts with a P/B/unknown frame */
  GOP_ISSUE_IDR_WITH_REFERENCES = 5,     /*!< an IDR descriptor lists reference frames */
  GOP_ISSUE_DUPLICATE_OUTPUT_FRAME = 6,  /*!< same source frame appears more than once in the plan */
  GOP_ISSUE_CROSS_OPEN_GOP_REF = 7,      /*!< reference crosses an open-GOP anchor boundary (warning) */
  GOP_ISSUE_CHAIN_ROOT_MISSING = 8,      /*!< transitive reference chain cannot reach an intra anchor */
  GOP_ISSUE_POC_ORDER_REGRESSION = 9,    /*!< reserved for display-order POC consistency checks */
  GOP_ISSUE_CROSS_CLOSED_GOP_REF = 10    /*!< reference crosses a closed IDR boundary (invalid chain) */
} EGopIssueCode;

typedef enum EGopSeverity {
  GOP_SEVERITY_WARNING = 0,
  GOP_SEVERITY_ERROR = 1
} EGopSeverity;

/*! How the reorganization treats an edit plan. */
typedef enum EGopReorgPolicy {
  GOP_POLICY_STRICT = 0,          /*!< use the plan exactly as supplied; report every defect */
  GOP_POLICY_REFERENCE_CLOSURE = 1, /*!< add transitive reference ancestors that the plan omitted */
  GOP_POLICY_SNAP_TO_ANCHOR = 2   /*!< expand each segment start backward to the nearest intra anchor */
} EGopReorgPolicy;

typedef enum EGopReorgStatus {
  GOP_REORG_OK = 0,          /*!< table built and no error-severity integrity issue */
  GOP_REORG_ISSUES = 1,      /*!< table built, but integrity validation found errors */
  GOP_REORG_INVALID_ARG = -1 /*!< invalid descriptor or plan arguments */
} EGopReorgStatus;

#ifdef __cplusplus

/*! One source frame descriptor. srcIndex is the frame ordinal in decode order
 *  and is the identity used by every reference set. */
struct SFrameDesc {
  int32_t srcIndex = -1;                 /*!< source frame ordinal; -1 uses the array position */
  EGopFrameType type = GOP_FRAME_UNKNOWN; /*!< frame type */
  int32_t poc = -1;                      /*!< picture order count; -1 if unavailable */
  std::vector<int32_t> refSrc;           /*!< reference frame set: source ordinals */
  bool isReference = true;               /*!< true if the frame is kept in the DPB as a reference */

  SFrameDesc() {}
  SFrameDesc(int32_t src, EGopFrameType frameType, std::initializer_list<int32_t> refs,
             int32_t pictureOrderCount = -1, bool reference = true)
      : srcIndex(src), type(frameType), poc(pictureOrderCount), refSrc(refs),
        isReference(reference) {}
};

/*! The mandatory reorganization table row:
 *  frame - type - reference frame set - reorganized references. */
struct SFrameRecord {
  int32_t outFrame = -1;                  /*!< 帧: position in the reorganized sequence (decode order) */
  int32_t srcFrame = -1;                  /*!< source frame ordinal */
  EGopFrameType type = GOP_FRAME_UNKNOWN; /*!< 类型 */
  int32_t poc = -1;
  int32_t gopId = -1;                     /*!< GOP assigned in the reorganized sequence */
  int32_t anchorOut = -1;                 /*!< output position of this GOP anchor, -1 for an orphan lead */
  std::vector<int32_t> refSrc;            /*!< 参考帧集: source ordinals copied from the descriptor */
  std::vector<int32_t> remappedRef;       /*!< 重组后参考: output ordinals; GOP_REORG_REF_INVALID if unresolved */
  uint32_t issueFlags = 0;                /*!< bitmask of EGopIssueCode attached to this row */
};

struct SIntegrityIssue {
  int32_t outFrame = -1;     /*!< output row where the problem was detected; -1 if not row-bound */
  int32_t srcFrame = -1;     /*!< source frame of the row */
  int32_t refSrc = -1;       /*!< source reference index involved, -1 if none */
  EGopIssueCode code = GOP_ISSUE_NONE;
  EGopSeverity severity = GOP_SEVERITY_ERROR;
  std::string message;
};

struct SGopInfo {
  int32_t gopId = -1;
  int32_t anchorOut = -1;             /*!< output position of the anchor; -1 for a leaderless group */
  int32_t anchorSrc = -1;              /*!< source ordinal of the anchor */
  EGopFrameType anchorType = GOP_FRAME_UNKNOWN;
  int32_t firstOut = -1;
  int32_t lastOut = -1;
  bool openGop = false;                /*!< anchored by a non-IDR I frame */
  bool crossBoundaryRef = false;       /*!< a kept reference edge crosses this GOP's boundary */
};

struct SReorgReport {
  EGopReorgStatus status = GOP_REORG_INVALID_ARG;
  int32_t srcFrameCount = 0;
  /*! The mandatory table, one row per output frame in output decode order. */
  std::vector<SFrameRecord> records;
  std::vector<SIntegrityIssue> issues;
  std::vector<SGopInfo> gops;
  int64_t reorgTimeUs = 0; /*!< measured core reorganization time in microseconds */

  int32_t ErrorCount() const;
  int32_t WarningCount() const;
  bool HasIssue(EGopIssueCode code) const;
};

/*! A half-open source range [begin, end) of contiguous frames in decode
 *  order. Concatenating segments in array order builds the edit timeline. */
struct SEditSegment {
  int32_t begin = 0;
  int32_t end = 0;

  SEditSegment() {}
  SEditSegment(int32_t beginPos, int32_t endPos) : begin(beginPos), end(endPos) {}
};

/*!
 * \brief GOP structure reorganizer.
 *
 * Typical flow:
 * \code
 *   CGopReorganizer reorg;
 *   reorg.SetSourceFrames(frames);          // frame/type/reference-set table
 *   SReorgReport report;
 *   reorg.ReorganizeSegments(segs, policy, &report);
 *   CGopReorganizer::DumpTable(report, stdout);
 *   if (report.status != GOP_REORG_OK) { inspect report.issues; }
 * \endcode
 */
class CGopReorganizer {
 public:
  CGopReorganizer();

  /*! Load the source frame table. The descriptors are copied. */
  EGopReorgStatus SetSourceFrames(const SFrameDesc* frames, int32_t frameCount);
  EGopReorgStatus SetSourceFrames(const std::vector<SFrameDesc>& frames);

  /*! Reorganize using an explicit output order: source ordinals in the desired
   *  output decode order. The report table is filled with remapped references. */
  EGopReorgStatus ReorganizeOrder(const int32_t* outputSrcOrder, int32_t outputCount,
                                  EGopReorgPolicy policy, SReorgReport* report) const;

  /*! Reorganize by concatenating half-open source segments. */
  EGopReorgStatus ReorganizeSegments(const SEditSegment* segments, int32_t segmentCount,
                                     EGopReorgPolicy policy, SReorgReport* report) const;
  EGopReorgStatus ReorganizeSegments(const std::vector<SEditSegment>& segments,
                                     EGopReorgPolicy policy, SReorgReport* report) const;

  const std::vector<SFrameDesc>& SourceFrames() const {
    return m_srcFrames;
  }

  /*! Print the mandatory table (frame/type/reference set/remapped references)
   *  plus the integrity issue list. \p file may be NULL for stdout. */
  static void DumpTable(const SReorgReport& report, FILE* file);

  static const char* FrameTypeName(EGopFrameType type);
  static const char* IssueCodeName(EGopIssueCode code);

 private:
  std::vector<SFrameDesc> m_srcFrames;
};

} // namespace gop
} // namespace openh264

#endif /* __cplusplus */

/* ----------------------------------------------------------------------- */
/* C ABI: stable, FFI-friendly entry points for C consumers and harnesses. */
/* ----------------------------------------------------------------------- */

typedef struct GopReorgFrameDesc {
  int32_t iSrcIndex;             /* source ordinal; ignored when building by array position */
  int32_t eType;                 /* EGopFrameType */
  int32_t iPoc;                  /* -1 if unknown */
  int32_t iRefCount;             /* number of entries in pRefSrc */
  const int32_t* pRefSrc;        /* reference frame set: source ordinals */
  int32_t bIsReference;           /* nonzero if the frame is a DPB reference */
} GopReorgFrameDesc;

typedef struct GopReorgSegment {
  int32_t iBegin;               /* half-open range start */
  int32_t iEnd;                  /* half-open range end */
} GopReorgSegment;

typedef struct GopReorgRecord {
  int32_t iOutFrame;             /* 帧: output position */
  int32_t iSrcFrame;             /* source ordinal */
  int32_t eType;                 /* 类型: EGopFrameType */
  int32_t iPoc;
  int32_t iGopId;
  int32_t iAnchorOut;
  int32_t iRefCount;
  int32_t* pRefSrc;              /* 参考帧集 (source ordinals), owned by GopReorgResult */
  int32_t iRemappedCount;
  int32_t* pRemappedRef;         /* 重组后参考 (output ordinals, GOP_REORG_REF_INVALID) */
  uint32_t uiIssueFlags;
} GopReorgRecord;

typedef struct GopReorgIssue {
  int32_t iOutFrame;
  int32_t iSrcFrame;
  int32_t iRefSrc;
  int32_t eCode;
  int32_t eSeverity;
  char szMessage[192];
} GopReorgIssue;

typedef struct GopReorgGop {
  int32_t iGopId;
  int32_t iAnchorOut;
  int32_t iAnchorSrc;
  int32_t eAnchorType;
  int32_t iFirstOut;
  int32_t iLastOut;
  int32_t bOpenGop;
  int32_t bCrossBoundaryRef;
} GopReorgGop;

typedef struct GopReorgResult {
  int32_t eStatus;               /* EGopReorgStatus */
  int32_t iSrcFrameCount;
  int32_t iOutFrameCount;
  GopReorgRecord* pRecords;      /* array of iOutFrameCount */
  int32_t iIssueCount;
  GopReorgIssue* pIssues;        /* array of iIssueCount */
  int32_t iGopCount;
  GopReorgGop* pGops;            /* array of iGopCount */
  int64_t iReorgUs;
} GopReorgResult;

#if defined(__GNUC__) || defined(__clang__)
#define GOP_REORG_API __attribute__((visibility("default")))
#elif defined(_WIN32)
#define GOP_REORG_API __declspec(dllexport)
#else
#define GOP_REORG_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

/*! Reorganize with an explicit output order. Returns 0 on call success (the
 *  outcome is in ppResult->eStatus), negative on invalid arguments. */
GOP_REORG_API int GopReorg_ReorganizeOrder(const GopReorgFrameDesc* pSrc, int32_t iSrcCount,
                                          const int32_t* pOrder, int32_t iOutCount,
                                          int32_t ePolicy, GopReorgResult** ppResult);

/*! Reorganize by concatenating half-open source segments. */
GOP_REORG_API int GopReorg_ReorganizeSegments(const GopReorgFrameDesc* pSrc, int32_t iSrcCount,
                                              const GopReorgSegment* pSegments, int32_t iSegCount,
                                              int32_t ePolicy, GopReorgResult** ppResult);

/*! Release a result returned by either entry point. */
GOP_REORG_API void GopReorg_FreeResult(GopReorgResult* pResult);

/*! Print the mandatory table and issues to pFile (NULL => stdout). */
GOP_REORG_API void GopReorg_DumpTable(const GopReorgResult* pResult, FILE* pFile);

GOP_REORG_API const char* GopReorg_FrameTypeName(int32_t eType);
GOP_REORG_API const char* GopReorg_IssueCodeName(int32_t eCode);

#ifdef __cplusplus
}
#endif

#endif /* OPENH264_GOP_REORG_H__ */
