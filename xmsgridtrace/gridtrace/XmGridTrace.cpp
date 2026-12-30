//------------------------------------------------------------------------------
/// \file
/// \ingroup extractor
/// \copyright (C) Copyright Aquaveo 2018. Distributed under FreeBSD License
/// (See accompanying file LICENSE or https://aqaveo.com/bsd/license.txt)
//------------------------------------------------------------------------------

//----- Included files ---------------------------------------------------------

// 1. Precompiled header

// 2. My own header
#include <xmsgridtrace/gridtrace/XmGridTrace.h>

// 3. Standard library headers
#include <algorithm>
#include <cmath>
#include <iterator>
#include <limits>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <utility>

// 4. External library headers

// 5. Shared code headers
#include <xmscore/math/math.h>
#include <xmscore/misc/XmError.h>
#include <xmscore/misc/XmLog.h>
#include <xmscore/misc/xmstype.h> // XM_ZERO_TOL
#include <xmscore/points/pt.h>
#include <xmsextractor/extractor/XmUGrid2dDataExtractor.h>
#include <xmsextractor/extractor/XmUGrid2dPolylineDataExtractor.h>
#include <xmsextractor/ugrid/XmUGridTriangles2d.h>
#include <xmsgrid/geometry/geoms.h>
#include <xmsgrid/ugrid/XmUGrid.h>

// 6. Non-shared code headers
#include <xmsgridtrace/gridtrace/detail/XmCellIndex2d.h>
#include <xmsgridtrace/gridtrace/detail/XmTriangleFinder2d.h>

//----- Forward declarations ---------------------------------------------------

//----- External globals -------------------------------------------------------

//----- Namespace declaration --------------------------------------------------

//----- Constants / Enumerations -----------------------------------------------

//----- Classes / Structs ------------------------------------------------------

//----- Internal functions -----------------------------------------------------
namespace xms
{
namespace
{
/// XMS Namespace

#ifdef CXX_TEST
/// \brief Count of point-location searches since it was last zeroed.
/// Test-build-only instrumentation for testTraceBenchmark. A trace's cost is dominated by
/// these searches, so the benchmark needs the count and not only wall time -- otherwise an
/// algorithmic win cannot be told apart from a faster machine. Not thread safe; the
/// benchmark is single threaded.
size_t g_searchCalls = 0;
/// \brief Adds a_n to the search count. Compiles away outside test builds.
#define XMGT_COUNT_SEARCH(a_n) (g_searchCalls += (a_n))
/// \brief Count of steps cut back to where they leave the field since it was last zeroed.
/// Test-build-only instrumentation, for testTraceBenchmark to confirm its boundary seeds
/// leave the grid.
size_t g_leavingSteps = 0;
/// \brief Count of cells those steps were cut against since it was last zeroed.
/// Test-build-only instrumentation. Cutting a step against only the cells near it is a pure
/// performance change with no effect on trace output, so a count of the cells is the only
/// thing that can tell it from cutting the step against the whole grid.
size_t g_leavingStepCells = 0;
/// \brief Records one leaving step and its a_n cells. Compiles away outside test builds.
#define XMGT_COUNT_LEAVING_STEP(a_n) (++g_leavingSteps, g_leavingStepCells += (a_n))
/// \brief Count of indexes of a grid's cells built since it was last zeroed.
/// Test-build-only instrumentation. Building one again for every leaving step would change no
/// trace, only undo what the index is there to save.
size_t g_cellIndexBuilds = 0;
/// \brief Counts one index built. Compiles away outside test builds.
#define XMGT_COUNT_CELL_INDEX_BUILD() (++g_cellIndexBuilds)
#else
/// \brief No-op outside test builds, so production traces pay nothing for instrumentation.
#define XMGT_COUNT_SEARCH(a_n) ((void)0)
/// \brief No-op outside test builds.
#define XMGT_COUNT_LEAVING_STEP(a_n) ((void)0)
/// \brief No-op outside test builds.
#define XMGT_COUNT_CELL_INDEX_BUILD() ((void)0)
#endif

//----- Class / Function definitions -------------------------------------------

/// Speed at or below which the field counts as still, as a fraction of the fastest the loaded
/// time steps reach anywhere on the grid. Relative because the tracer is never told the units
/// of speed or of time: the absolute 1e-4 this replaces was a crawl in metres per second but an
/// ordinary groundwater speed in metres per day, and it ended every trace in a uniformly slow
/// field at its first step.
const double kStillFraction = 1e-4;
/// First step of a trace where there is nothing to derive one from, in the time series' own
/// units: no max change distance, or a field still everywhere in both loaded steps, which
/// leaves no speed to divide by. It is the fixed value every trace used to begin with.
const double kFallbackDeltaT = 1.0;

//------------------------------------------------------------------------------
/// \brief Whether a velocity counts as still.
/// \param[in] a_vx The x component
/// \param[in] a_vy The y component
/// \param[in] a_stillSpeed The speed at or below which the field is still
/// \return true if the speed is at most a_stillSpeed
//------------------------------------------------------------------------------
bool iIsStill(double a_vx, double a_vy, double a_stillSpeed)
{
  return a_vx * a_vx + a_vy * a_vy <= a_stillSpeed * a_stillSpeed;
} // iIsStill

//------------------------------------------------------------------------------
/// \brief Which cells a field can be extracted from.
///
/// The rules are XmUGrid2dDataExtractor's, which the field was once looked up with. A field is
/// interpolated only within active cells, and the peak speed is taken over the same ones.
///
/// Empty activity is all cells active; LOC_CELLS activity is used as given; LOC_POINTS activity
/// switches off every cell touching an inactive point; and any other location -- LOC_UNKNOWN is
/// the only one left -- is all cells active. A bitset shorter than the grid is read within its
/// bounds rather than rejected: a cell past its end reads as inactive, a point past its end is
/// left alone.
/// \param[in] a_ugrid The grid
/// \param[in] a_activity The activity; empty means all active
/// \param[in] a_activityLoc Whether a_activity is per point or per cell
/// \return One flag per cell, nonzero where the cell is active
//------------------------------------------------------------------------------
std::vector<char> iCellActivity(const XmUGrid& a_ugrid,
                                const DynBitset& a_activity,
                                DataLocationEnum a_activityLoc)
{
  const int cellCount = a_ugrid.GetCellCount();
  std::vector<char> cellActive(cellCount, 1);
  if (!a_activity.empty() && a_activityLoc == DataLocationEnum::LOC_CELLS)
  {
    for (int cellIdx = 0; cellIdx < cellCount; ++cellIdx)
      cellActive[cellIdx] = cellIdx < (int)a_activity.size() && a_activity[cellIdx];
  }
  else if (!a_activity.empty() && a_activityLoc == DataLocationEnum::LOC_POINTS)
  {
    VecInt adjacentCells;
    const int pointCount = std::min(a_ugrid.GetPointCount(), (int)a_activity.size());
    for (int pointIdx = 0; pointIdx < pointCount; ++pointIdx)
    {
      if (a_activity[pointIdx])
        continue;
      a_ugrid.GetPointAdjacentCells(pointIdx, adjacentCells);
      for (int cellIdx : adjacentCells)
        cellActive[cellIdx] = 0;
    }
  }
  return cellActive;
} // iCellActivity

//------------------------------------------------------------------------------
/// \brief The fastest speed a time step's field reaches anywhere it can be extracted.
///
/// Only vectors that interpolation can reach are counted: the vectors of active cells, or the
/// points of active cells for point data. An inactive location can hold anything, and a
/// placeholder there large enough to dominate would make every real speed look still. Every
/// extracted value is a convex combination of the counted ones -- within a triangle, between a
/// cell's points and its centroid, among the cells around a point -- so no extracted speed can
/// exceed the result.
/// \param[in] a_ugrid The grid the vectors belong to
/// \param[in] a_scalars The vectors, one per point or one per cell
/// \param[in] a_scalarLoc Whether a_scalars is per point or per cell
/// \param[in] a_cellActive Which cells are active, one flag per cell; see iCellActivity
/// \return The peak speed, or 0 when nothing is active
//------------------------------------------------------------------------------
double iPeakSpeed(const XmUGrid& a_ugrid,
                  const VecPt3d& a_scalars,
                  DataLocationEnum a_scalarLoc,
                  const std::vector<char>& a_cellActive)
{
  // Two values that are not speeds give 0, which raises no peak. XM_NODATA is what stands for a
  // field that cannot be interpolated, so a caller handing it back is passing a marker rather
  // than a velocity. A non-finite square comes from an infinity or a NaN in the input, and has
  // no ordering to take a maximum over.
  auto speedSquared = [](const Pt3d& a_vector) {
    if (EQ_TOL(a_vector.x, XM_NODATA, 1) || EQ_TOL(a_vector.y, XM_NODATA, 1))
      return 0.0;
    const double squared = a_vector.x * a_vector.x + a_vector.y * a_vector.y;
    return std::isfinite(squared) ? squared : 0.0;
  };

  double peakSquared = 0.0;
  // Point data only for LOC_POINTS, because that is the one location the field is looked up in
  // as point data -- every other location, LOC_UNKNOWN included, is read as one vector per
  // cell.
  if (a_scalarLoc == DataLocationEnum::LOC_POINTS)
  {
    VecInt adjacentCells;
    const int pointCount = std::min(a_ugrid.GetPointCount(), (int)a_scalars.size());
    for (int pointIdx = 0; pointIdx < pointCount; ++pointIdx)
    {
      // Only a point that would raise the peak has its cells looked at, which few do.
      const double squared = speedSquared(a_scalars[pointIdx]);
      if (squared <= peakSquared)
        continue;
      a_ugrid.GetPointAdjacentCells(pointIdx, adjacentCells);
      if (std::any_of(adjacentCells.begin(), adjacentCells.end(),
                      [&](int a_cellIdx) { return a_cellActive[a_cellIdx] != 0; }))
        peakSquared = squared;
    }
  }
  else
  {
    const int cellCount = std::min(a_ugrid.GetCellCount(), (int)a_scalars.size());
    for (int cellIdx = 0; cellIdx < cellCount; ++cellIdx)
    {
      if (a_cellActive[cellIdx])
        peakSquared = std::max(peakSquared, speedSquared(a_scalars[cellIdx]));
    }
  }
  return sqrt(peakSquared);
} // iPeakSpeed

//------------------------------------------------------------------------------
/// \brief Whether a reason means the trace can never advance again.
/// \param[in] a_reason The exit reason
/// \return true if no amount of further time step data can move the trace
//------------------------------------------------------------------------------
bool iIsTerminal(XmGridTraceExitEnum a_reason)
{
  return a_reason != GTEXIT_NOT_STARTED && a_reason != GTEXIT_WAITING_FOR_TIME_STEP;
} // iIsTerminal

////////////////////////////////////////////////////////////////////////////////
/// One loaded time step's velocities, and which cells they can be looked up in.
struct StepField
{
  VecFlt m_x; ///< x components, one per point or one per cell; floats, as they always were
  VecFlt m_y; ///< y components, parallel to m_x
  /// Whether they are per point or per cell. Any location but LOC_POINTS is per cell.
  DataLocationEnum m_scalarLoc = DataLocationEnum::LOC_UNKNOWN;
  std::vector<char> m_cellActive; ///< One flag per cell; see iCellActivity
};

//------------------------------------------------------------------------------
/// \brief Refuses a time step whose arrays are not the grid's size.
/// \param[in] a_ugrid The grid
/// \param[in] a_scalarCount How many vectors there are
/// \param[in] a_scalarLoc Whether they are per point or per cell
/// \param[in] a_activity The activity; empty means all active
/// \param[in] a_activityLoc Whether a_activity is per point or per cell; not checked if neither
/// \throws std::invalid_argument if either is the wrong size. The messages are the ones
///         XmUGrid2dDataExtractor gave when it held the vectors.
//------------------------------------------------------------------------------
void iCheckSizes(const XmUGrid& a_ugrid,
                 size_t a_scalarCount,
                 DataLocationEnum a_scalarLoc,
                 const DynBitset& a_activity,
                 DataLocationEnum a_activityLoc)
{
  const size_t pointCount = a_ugrid.GetPointCount();
  const size_t cellCount = a_ugrid.GetCellCount();
  if (a_scalarLoc == DataLocationEnum::LOC_POINTS)
  {
    if (a_scalarCount != pointCount)
      throw std::invalid_argument("Invalid point scalar size in 2D data extractor.");
  }
  else if (a_scalarCount != cellCount)
    throw std::invalid_argument("Invalid cell scalar size in 2D data extractor.");
  if (a_activity.empty())
    return;
  if (a_activityLoc == DataLocationEnum::LOC_POINTS && a_activity.size() != pointCount)
    throw std::invalid_argument("Invalid point activity size in 2D data extractor.");
  if (a_activityLoc == DataLocationEnum::LOC_CELLS && a_activity.size() != cellCount)
    throw std::invalid_argument("Invalid cell activity size in 2D data extractor.");
} // iCheckSizes

//------------------------------------------------------------------------------
/// \brief A time step's vector at one corner of a triangle.
///
/// Data on points has one there. Data on cells is the cell's own at its centroid, and at a
/// point the average of the active cells around it, which is worked out here, for the corners
/// a trace comes to, the way XmUGrid2dDataExtractor works it out for every point of a grid.
/// \param[in] a_ugrid The grid
/// \param[in] a_field The time step
/// \param[in] a_ptIdx The corner, as XmTrianglePlace gives it
/// \param[in,out] a_adjacentCells Scratch, passed in to reuse its memory
/// \return The vector; no-data at a point with no active cell around it
//------------------------------------------------------------------------------
Pt2f iVectorAtCorner(const XmUGrid& a_ugrid,
                     const StepField& a_field,
                     int a_ptIdx,
                     VecInt& a_adjacentCells)
{
  const int pointCount = a_ugrid.GetPointCount();
  if (a_field.m_scalarLoc == DataLocationEnum::LOC_POINTS || a_ptIdx >= pointCount)
  {
    const int idx = a_ptIdx >= pointCount ? a_ptIdx - pointCount : a_ptIdx;
    return Pt2f(a_field.m_x[idx], a_field.m_y[idx]);
  }

  double sumX = 0.0, sumY = 0.0;
  int activeCount = 0;
  a_ugrid.GetPointAdjacentCells(a_ptIdx, a_adjacentCells);
  for (const int cellIdx : a_adjacentCells)
  {
    if (!a_field.m_cellActive[cellIdx])
      continue;
    sumX += a_field.m_x[cellIdx];
    sumY += a_field.m_y[cellIdx];
    ++activeCount;
  }
  if (activeCount == 0)
    return Pt2f(XM_NODATA);
  return Pt2f(static_cast<float>(sumX / activeCount), static_cast<float>(sumY / activeCount));
} // iVectorAtCorner

//------------------------------------------------------------------------------
/// \brief A time step's vector at a place in a triangle.
///
/// Worked out exactly as XmUGrid2dDataExtractor::ExtractData does -- float values summed in
/// double, then narrowed to float -- so that in the same triangle it is the same vector, bit for
/// bit, and not merely close. Where a point is in more than one triangle, that one may have taken
/// another; see XmTriangleFinder2d.
/// \param[in] a_ugrid The grid
/// \param[in] a_field The time step
/// \param[in] a_place The place
/// \param[in,out] a_adjacentCells Scratch, passed in to reuse its memory
/// \return The vector
//------------------------------------------------------------------------------
Pt2f iVectorAtPlace(const XmUGrid& a_ugrid,
                    const StepField& a_field,
                    const XmTrianglePlace& a_place,
                    VecInt& a_adjacentCells)
{
  double interpX = 0.0, interpY = 0.0;
  for (size_t i = 0; i < a_place.m_ptIdxs.size(); ++i)
  {
    const Pt2f corner = iVectorAtCorner(a_ugrid, a_field, a_place.m_ptIdxs[i], a_adjacentCells);
    interpX += corner.x * a_place.m_weights[i];
    interpY += corner.y * a_place.m_weights[i];
  }
  return Pt2f(static_cast<float>(interpX), static_cast<float>(interpY));
} // iVectorAtPlace

//------------------------------------------------------------------------------
/// \brief Makes a grid of triangles between some of a grid's points.
/// \param[in] a_points The grid's points
/// \param[in] a_corners The points at the triangles' corners, three for each
/// \param[in] a_otherPoints Points the new grid has whether or not a triangle uses them
/// \return A grid of those triangles, in the order given, and of only those points, in the order
///         they are in a_points
//------------------------------------------------------------------------------
std::shared_ptr<XmUGrid> iGridOfTriangles(const VecPt3d& a_points,
                                          const VecInt& a_corners,
                                          const VecInt& a_otherPoints)
{
  VecInt usedPoints = a_corners;
  usedPoints.insert(usedPoints.end(), a_otherPoints.begin(), a_otherPoints.end());
  std::sort(usedPoints.begin(), usedPoints.end());
  usedPoints.erase(std::unique(usedPoints.begin(), usedPoints.end()), usedPoints.end());

  VecPt3d points;
  points.reserve(usedPoints.size());
  for (const int pointIdx : usedPoints)
    points.push_back(a_points[pointIdx]);

  VecInt cells;
  for (size_t i = 0; i < a_corners.size(); ++i)
  {
    if (i % 3 == 0)
      cells.insert(cells.end(), {XMU_TRIANGLE, 3});
    const auto used = std::lower_bound(usedPoints.begin(), usedPoints.end(), a_corners[i]);
    cells.push_back(static_cast<int>(used - usedPoints.begin()));
  }
  return XmUGrid::New(points, cells);
} // iGridOfTriangles
//------------------------------------------------------------------------------
/// \brief Makes a grid of the part of another that decides where a step crosses its cells.
///
/// That is the triangles of every cell the step could touch, whatever its activity, and of the
/// grid's extreme cells, and the grid's extreme points. XmUGrid2dPolylineDataExtractor sizes the
/// tolerances it finds crossings by from the triangles: how far they reach, and the narrowest. It
/// sizes the one that tells whether a place is in any of them from all of the points, even those
/// that no cell uses. So with the extreme ones there it finds what it would in all of the grid.
/// Without them a step that passes very near a cell's corner can be cut to one side of it, or one
/// that crosses a very thin gap between cells can be cut there.
/// \param[in] a_ugrid The other grid
/// \param[in] a_index The index of its cells
/// \param[in,out] a_finder What cuts them into triangles. It has to be the one for data on points,
///                whose triangles have only the grid's own points at their corners.
/// \param[in] a_pt0 Where the step starts
/// \param[in] a_pt1 Where it ends
/// \return A grid of those triangles, in the order their cells are in the grid
//------------------------------------------------------------------------------
std::shared_ptr<XmUGrid> iGridAlongStep(const XmUGrid& a_ugrid,
                                        const XmCellIndex2d& a_index,
                                        XmTriangleFinder2d& a_finder,
                                        const Pt3d& a_pt0,
                                        const Pt3d& a_pt1)
{
  VecInt along;
  a_index.CellsAlongSegment(a_pt0, a_pt1, along);
  const VecInt& extremes = a_index.ExtremeCells();
  VecInt cells;
  std::set_union(along.begin(), along.end(), extremes.begin(), extremes.end(),
                 std::back_inserter(cells));
  XMGT_COUNT_LEAVING_STEP(cells.size());

  VecInt corners;
  for (const int cellIdx : cells)
    a_finder.AddTriangles(cellIdx, corners);
  // A finder for data on cells gives centroids too, which are past the last of the points.
  XM_ASSERT(std::all_of(corners.begin(), corners.end(),
                        [&](int a_ptIdx) { return a_ptIdx < a_ugrid.GetPointCount(); }));
  return iGridOfTriangles(a_ugrid.GetLocations(), corners, a_index.ExtremePoints());
} // iGridAlongStep

////////////////////////////////////////////////////////////////////////////////
/// One trace in progress, and everything about it that has to survive a time step change.
///
/// A trace stops when it reaches the second of the two loaded time steps and continues once
/// a later one is supplied. Position and time are the obvious carry-overs; the rest are the
/// ones whose absence would be a silent defect. The distance and elapsed-time budgets are
/// whole-trace, not per-window. The step size and previous velocity feed the subdivision
/// tests, which compare each step against the one before it -- restarting those at a window
/// boundary would kink the path exactly where the time step changes, which is the one place
/// this has to be smooth.
struct TraceState
{
  Pt3d m_pt;                 ///< current position
  double m_ptTime = 0;       ///< time the trace was released; never advanced
  double m_elapsedTime = 0;  ///< time advanced since release, against m_maxTracingTime
  double m_distTraveled = 0; ///< distance covered, against m_maxTracingDistance
  /// Adaptive step size carried into the next step. Zero until the trace has one: StepTrace
  /// picks the first once the seed has been evaluated, because deriving it needs the seed's
  /// speed.
  double m_deltaT = 0;
  double m_vx = 0;           ///< velocity x at m_pt, for the subdivision tests
  double m_vy = 0;           ///< velocity y at m_pt, for the subdivision tests
  double m_mag = 0;          ///< speed at m_pt, for the change-in-velocity test
  /// Speed of the field at the seed when it was released, unscaled by the vector multiplier,
  /// or XM_NODATA where the seed was never evaluated. Held apart from m_mag, which advances
  /// with the trace and picks up the multiplier from the first step onward; this one is
  /// written once and never again.
  double m_seedMagnitude = XM_NODATA;
  /// The grid point or cell the seed was placed at by StartTracesAtIndices, or -1 for a seed
  /// placed at a position. An indexed seed's activity is decided by the grid rather than by
  /// where it lands; see SeedIsActive.
  int m_seedIdx = -1;
  /// Whether m_seedIdx is a point or a cell. Unused while m_seedIdx is -1.
  DataLocationEnum m_seedLoc = DataLocationEnum::LOC_UNKNOWN;
  bool m_started = false;    ///< the seed has been evaluated and recorded
  /// The trace has crossed the grid's boundary and coasts at the velocity it crossed
  /// with, held in m_vx and m_vy; see CoastTrace. Carried across time steps like the rest, so
  /// a resumed trace carries on along the same line rather than looking for a field there is
  /// none of.
  bool m_coasting = false;
  /// Why it stopped, or that it is waiting. Doubles as the resume flag -- see iIsTerminal --
  /// so there is one source of truth rather than a reason and a separate finished bool that
  /// could disagree.
  XmGridTraceExitEnum m_exitReason = GTEXIT_NOT_STARTED;
  VecPt3d m_trace; ///< positions so far
  VecDbl m_times;  ///< times so far, parallel to m_trace
};

////////////////////////////////////////////////////////////////////////////////
/// Implementation for XmGridTrace
class XmGridTraceImpl : public XmGridTrace
{
public:
  XmGridTraceImpl(std::shared_ptr<XmUGrid> a_ugrid);
  ~XmGridTraceImpl(){};

  double GetVectorMultiplier() const final;
  void SetVectorMultiplier(const double a_vectorMultiplier) final;

  double GetMaxTracingTime() const final;
  void SetMaxTracingTime(const double a_maxTracingTime) final;

  double GetMaxTracingDistance() const final;
  void SetMaxTracingDistance(const double a_maxTracingDistance) final;

  double GetMinDeltaTime() const final;
  void SetMinDeltaTime(const double a_minDeltaTime) final;

  double GetMaxChangeDistance() const final;
  void SetMaxChangeDistance(const double a_maxChangeDistance) final;

  double GetMaxChangeVelocity() const final;
  void SetMaxChangeVelocity(const double a_maxChangeVelocity) final;

  double GetMaxChangeDirectionInRadians() const final;
  void SetMaxChangeDirectionInRadians(const double a_maxChangeDirection) final;

  void AddGridScalarsAtTime(const VecPt3d& a_scalars,
                            DataLocationEnum a_scalarLoc,
                            const xms::DynBitset& a_activity,
                            DataLocationEnum a_activityLoc,
                            double a_time) final;

  void TracePoint(const Pt3d& a_pt,
                  const double& a_ptTime,
                  VecPt3d& a_outTrace,
                  VecDbl& a_outTimes) final;

  void StartTraces(const VecPt3d& a_pts, const VecDbl& a_ptTimes) final;
  int ContinueTraces() final;
  void GetTraceResults(std::vector<VecPt3d>& a_outTraces,
                       std::vector<VecDbl>& a_outTimes,
                       std::vector<XmGridTraceExitEnum>& a_outExitReasons) const final;

  XmGridTraceExitEnum GetExitReason() const final;
  const std::string& GetExitMessage() const final;
  void GetSeedMagnitudes(VecDbl& a_outMagnitudes) const final;
  void SampleVectors(const VecPt3d& a_pts,
                     double a_time,
                     VecPt3d& a_outPts,
                     VecPt3d& a_outVectors) const final;

  double GetInitialDeltaTime() const final;
  void SetInitialDeltaTime(double a_initialDeltaTime) final;

  bool StartTracesAtIndices(const VecInt& a_indices,
                            DataLocationEnum a_indexLoc,
                            const VecDbl& a_ptTimes) final;

private:
  void StepTrace(TraceState& a_state);
  XmGridTraceExitEnum CoastTrace(TraceState& a_state) const;
  size_t FindWhereStepLeaves(const VecPt3d& a_points,
                             XmUGridTriangles2d& a_triangles,
                             bool& a_leavesGrid) const;
  void RecordExit(TraceState& a_state, XmGridTraceExitEnum a_reason);
  double StillSpeed() const;
  double FirstDeltaT(double a_vx, double a_vy, double a_stillSpeed) const;
  bool StillAtBothSteps(const Pt3d& a_atTime1, const Pt3d& a_atTime2, double a_stillSpeed) const;
  bool SeedIsActive(const TraceState& a_state) const;
  double SearchSurfaceZ(const Pt3d& a_pt, double a_missZ) const;
  const std::shared_ptr<const XmCellIndex2d>& CellIndex() const;
  XmTriangleFinder2d& Finder(DataLocationEnum a_dataLoc) const;
  bool FindPlace(const Pt3d& a_pt, const StepField& a_field, XmTrianglePlace& a_place) const;

  bool GetVectorAtLocationAndTime(const xms::Pt3d& a_pt,
                                  double a_currentTime,
                                  xms::Pt3d& a_data,
                                  xms::Pt3d* a_atTime1 = nullptr,
                                  xms::Pt3d* a_atTime2 = nullptr,
                                  double* a_lookupZ = nullptr) const;

  std::shared_ptr<XmUGrid> m_ugrid;                ///< UGrid for the TracePoint operation
  double m_vectorMultiplier=1;          ///< multiplier for all vectors in grid
  double m_maxTracingTime=-1;           ///< maximum time for trace
  double m_maxTracingDistance=-1;       ///< maximum distance for trace
  double m_minDeltaTime=1;              ///< minimum time per trace step
  double m_maxChangeDistance=-1;        ///< maximum distance per trace step
  double m_maxChangeVelocity=-1;        ///< maximum change in velocity per trace step
  double m_maxChangeDirectionInRadians=XM_PI/4; ///< maxmium change in direction per trace step
  double m_initialDeltaTime=-1;         ///< first step of a trace; <= 0 derives it from the field

  /// The first time step's velocities. Null until two time steps have been added.
  std::unique_ptr<const StepField> m_field1;
  double m_time1=-1;  ///< time of the first time step
  double m_peakSpeed1=0; ///< fastest speed in the first time step's field; see iPeakSpeed
  /// The second time step's velocities. Null until a time step has been added.
  std::unique_ptr<const StepField> m_field2;
  double m_time2=-1;        ///< time of the second time step
  double m_peakSpeed2=0;    ///< fastest speed in the second time step's field; see iPeakSpeed
  xms::DynBitset m_activity2; ///< activity of the second time step, to compare with the next
  /// Data location of the second time step's activity, to compare with the next. Decides how
  /// the activity bitset maps onto cell activity.
  DataLocationEnum m_activityLoc2 = DataLocationEnum::LOC_UNKNOWN;
  /// Whether a point is in the same place in both time steps, which it is when the two agree on
  /// activity and on both data locations. When they do, one search serves both steps.
  bool m_sharedAcrossTime = false;
  /// Finds the cells near a point, to look the field up there, and near a step that leaves the
  /// field, to cut it back where it does. Null until a trace first needs it. It and the finders
  /// below are made and added to by lookups, which are const. That makes the tracer unsafe to
  /// share across threads, which it already was.
  mutable std::shared_ptr<const XmCellIndex2d> m_cellIndex;
  /// Finds the triangle a point is in for data on points, and has the triangles that a step
  /// leaving the field is cut against, whatever the data is on. Null until a trace first needs it.
  /// Neither finder is tied to a time step, so a triangle made for one serves every later one.
  mutable std::unique_ptr<XmTriangleFinder2d> m_pointDataFinder;
  /// Finds the triangle a point is in for data on cells, likewise
  mutable std::unique_ptr<XmTriangleFinder2d> m_cellDataFinder;
  mutable VecInt m_adjacentCells; ///< The cells around a point; kept to reuse its memory
  /// Traces started by StartTraces or StartTracesAtIndices and advanced by ContinueTraces.
  /// Empty unless a batch is in flight; one batch per tracer, because the time step window it
  /// runs against is itself instance state.
  std::vector<TraceState> m_batch;

  /// Why the last trace operation ended. Kept beside the message so the single-point
  /// TracePoint can answer the same question GetTraceResults answers per seed.
  XmGridTraceExitEnum m_exitReason = GTEXIT_NOT_STARTED;
  std::string m_exitMessage; ///< exit message for the last trace operation
protected:
};
double iGetDirAsCosTheta(double a_vx0, double a_vy0, double a_vx1, double a_vy1)
{
  // Should be the cosine of the angle
  double mag0 = sqrt(a_vx0 * a_vx0 + a_vy0 * a_vy0);
  double mag1 = sqrt(a_vx1 * a_vx1 + a_vy1 * a_vy1);
  return (a_vx0 * a_vx1 + a_vy0 * a_vy1) / (mag0 * mag1);
}
//------------------------------------------------------------------------------
/// \brief Construct a new XmGridTrace using a UGrid.
/// \param[in] a_ugrid The UGrid to construct a grid trace for
//------------------------------------------------------------------------------
XmGridTraceImpl::XmGridTraceImpl(std::shared_ptr<XmUGrid> a_ugrid)
: m_ugrid(a_ugrid)
{
}

////////////////////////////////////////////////////////////////////////////////
/// \class XmGridTraceImpl
/// \brief Implementation for XmGridTrace
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
/// \brief Returns the vector multiplier
//------------------------------------------------------------------------------
double XmGridTraceImpl::GetVectorMultiplier() const
{
  return m_vectorMultiplier;
} // XmGridTraceImpl::GetVectorMultiplier
//------------------------------------------------------------------------------
/// \brief Sets the vector multiplier
/// \param[in] a_vectorMultiplier the new vector multiplier
//------------------------------------------------------------------------------
void XmGridTraceImpl::SetVectorMultiplier(const double a_vectorMultiplier)
{
  m_vectorMultiplier = a_vectorMultiplier;
} // XmGridTraceImpl::GetVectorMultiplier
//------------------------------------------------------------------------------
/// \brief Returns the Max Tracing Time
//------------------------------------------------------------------------------
double XmGridTraceImpl::GetMaxTracingTime() const
{
  return m_maxTracingTime;
} // XmGridTraceImpl::GetMaxTracingTime
//------------------------------------------------------------------------------
/// \brief Sets the max tracing time
/// \param[in] a_maxTracingTime the new max tracing time
//------------------------------------------------------------------------------
void XmGridTraceImpl::SetMaxTracingTime(const double a_maxTracingTime)
{
  m_maxTracingTime = a_maxTracingTime;
} // XmGridTraceImpl::SetMaxTracingTime
//------------------------------------------------------------------------------
/// \brief Returns the Max Tracing Distance
//------------------------------------------------------------------------------
double XmGridTraceImpl::GetMaxTracingDistance() const
{
  return m_maxTracingDistance;
} // XmGridTraceImpl::GetMaxTracingDistance
//------------------------------------------------------------------------------
/// \brief Sets the max tracing distance
/// \param[in] a_maxTracingDistance the new max tracing distance
//------------------------------------------------------------------------------
void XmGridTraceImpl::SetMaxTracingDistance(const double a_maxTracingDistance)
{
  m_maxTracingDistance = a_maxTracingDistance;
} // XmGridTraceImpl::SetMaxTracingDistance
//------------------------------------------------------------------------------
/// \brief Returns the min delta time
//------------------------------------------------------------------------------
double XmGridTraceImpl::GetMinDeltaTime() const
{
  return m_minDeltaTime;
} // XmGridTraceImpl::GetMinDeltaTime
//------------------------------------------------------------------------------
/// \brief Sets the min delta time
/// \param[in] a_minDeltaTime the new min delta time
//------------------------------------------------------------------------------
void XmGridTraceImpl::SetMinDeltaTime(const double a_minDeltaTime)
{
  if (a_minDeltaTime <= 0) // Must have an exit condition to avoid infinite loops
  {
    m_minDeltaTime = XM_ZERO_TOL;
  }
  else
  {
    m_minDeltaTime = a_minDeltaTime;
  }
} // XmGridTraceImpl::SetMinDeltaTime
//------------------------------------------------------------------------------
/// \brief Returns the max change distance
//------------------------------------------------------------------------------
double XmGridTraceImpl::GetMaxChangeDistance() const
{
  return m_maxChangeDistance;
} // XmGridTraceImpl::GetMaxChangeDistance
//------------------------------------------------------------------------------
/// \brief Sets the max change distance
/// \param[in] a_maxChangeDistance the new max change distance
//------------------------------------------------------------------------------
void XmGridTraceImpl::SetMaxChangeDistance(const double a_maxChangeDistance)
{
  m_maxChangeDistance = a_maxChangeDistance;
} // XmGridTraceImpl::SetMaxChangeDistance
//------------------------------------------------------------------------------
/// \brief Returns the max change in velcoity
//------------------------------------------------------------------------------
double XmGridTraceImpl::GetMaxChangeVelocity() const
{
  return m_maxChangeVelocity;
} // XmGridTraceImpl::GetMaxChangeVelocity
//------------------------------------------------------------------------------
/// \brief Sets the max change in velocity
/// \param[in] a_maxChangeVelocity the new max change in velocity
//------------------------------------------------------------------------------
void XmGridTraceImpl::SetMaxChangeVelocity(const double a_maxChangeVelocity)
{
  m_maxChangeVelocity = a_maxChangeVelocity;
} // XmGridTraceImpl::SetMaxChangeVelocity
//------------------------------------------------------------------------------
/// \brief Returns the max change in direction in radians
//------------------------------------------------------------------------------
double XmGridTraceImpl::GetMaxChangeDirectionInRadians() const
{
  return m_maxChangeDirectionInRadians;
} // XmGridTraceImpl::GetMaxChangeDirectionInRadians
//------------------------------------------------------------------------------
/// \brief Sets the max change in direction in radians
/// \param[in] a_maxChangeDirection the new max change in direction in radians
//------------------------------------------------------------------------------
void XmGridTraceImpl::SetMaxChangeDirectionInRadians(const double a_maxChangeDirection)
{
  if (a_maxChangeDirection > XM_PI || a_maxChangeDirection < 0)
  {
  }
  m_maxChangeDirectionInRadians = a_maxChangeDirection;
} // XmGridTraceImpl::SetMaxChangeDirectionInRadians
//------------------------------------------------------------------------------
/// \brief Returns the step size a trace begins with
/// \return the initial delta time, or a value <= 0 when it is derived from the field
//------------------------------------------------------------------------------
double XmGridTraceImpl::GetInitialDeltaTime() const
{
  return m_initialDeltaTime;
} // XmGridTraceImpl::GetInitialDeltaTime
//------------------------------------------------------------------------------
/// \brief Sets the step size a trace begins with
/// \param[in] a_initialDeltaTime the first step, or <= 0 to derive it from the field
//------------------------------------------------------------------------------
void XmGridTraceImpl::SetInitialDeltaTime(double a_initialDeltaTime)
{
  m_initialDeltaTime = a_initialDeltaTime;
} // XmGridTraceImpl::SetInitialDeltaTime
//------------------------------------------------------------------------------
/// \brief returns why the last trace operation ended
/// \return the exit reason of the last trace operation
//------------------------------------------------------------------------------
XmGridTraceExitEnum XmGridTraceImpl::GetExitReason() const
{
  return m_exitReason;
} // XmGridTraceImpl::GetExitReason
//------------------------------------------------------------------------------
/// \brief returns a message describing what caused trace to exit
/// \return the exit message of the last trace operation
//------------------------------------------------------------------------------
const std::string& XmGridTraceImpl::GetExitMessage() const
{
  return m_exitMessage;
} // XmGridTraceImpl::GetExitMessage
//------------------------------------------------------------------------------
/// \brief Assigns velocity vectors to each point or cell for a time step,
///        keeping the previous step, and dropping the one before that
///        for a maximum of two time steps.
/// \param[in] a_scalars The velocity vectors
/// \param[in] a_scalarLoc Whether the vectors are assigned to cells or points. LOC_UNKNOWN is
///            taken as LOC_CELLS.
/// \param[in] a_activity Whether each cell or point is active. Empty means they all are.
/// \param[in] a_activityLoc Whether the activities are assigned to cells or points. If
///            LOC_UNKNOWN, a_activity is ignored and everything is active.
/// \param[in] a_time The time of the scalars
/// \throws std::invalid_argument if a_scalars, or a_activity that is not empty or ignored, is
///         not one per point or cell of the grid, whichever it is said to be on. The loaded time
///         steps are left as they were.
//------------------------------------------------------------------------------
void XmGridTraceImpl::AddGridScalarsAtTime(const VecPt3d& a_scalars,
                                           DataLocationEnum a_scalarLoc,
                                           const xms::DynBitset& a_activity,
                                           DataLocationEnum a_activityLoc,
                                           double a_time)
{
  iCheckSizes(*m_ugrid, a_scalars.size(), a_scalarLoc, a_activity, a_activityLoc);

  // Whatever could run out of memory comes before any loaded step is let go of.
  auto field = std::make_unique<StepField>();
  field->m_x.reserve(a_scalars.size());
  field->m_y.reserve(a_scalars.size());
  for (auto& pt : a_scalars)
  {
    field->m_x.push_back((float)pt.x);
    field->m_y.push_back((float)pt.y);
  }
  field->m_scalarLoc = a_scalarLoc;
  field->m_cellActive = iCellActivity(*m_ugrid, a_activity, a_activityLoc);
  const double peakSpeed = iPeakSpeed(*m_ugrid, a_scalars, a_scalarLoc, field->m_cellActive);
  DynBitset activity = a_activity;

  if (m_field2)
  {
    m_field1 = std::move(m_field2);
    m_time1 = m_time2;
    m_peakSpeed1 = m_peakSpeed2;
  }

  // One search serves both time steps when they agree on everything a point's place depends on
  // besides the grid: the data location, which decides how cells are cut into triangles --
  // LOC_CELLS around their centroids and LOC_POINTS between their own points -- and the
  // activity, which decides the cells to look in. All of the terms are load-bearing:
  // a_activityLoc decides how the same bitset maps onto cells, and a place in one kind of
  // triangle means nothing in the other.
  m_sharedAcrossTime = m_field1 && a_activity == m_activity2 &&
                       a_scalarLoc == m_field1->m_scalarLoc && a_activityLoc == m_activityLoc2;
  m_time2 = a_time;
  m_activity2 = std::move(activity);
  m_activityLoc2 = a_activityLoc;
  m_peakSpeed2 = peakSpeed;
  m_field2 = std::move(field);
} // XmGridTraceImpl::AddGridScalarsAtTime
//------------------------------------------------------------------------------
/// \brief The speed at or below which the field counts as still in the loaded window.
///
/// A fraction of the fastest either loaded time step reaches, scaled by the vector multiplier
/// like every velocity the tracer steps with. Zero for a field that is still everywhere, in
/// which case only an exactly zero velocity is still -- and that is every velocity there is.
/// \return The still speed, in the units the tracer steps with
//------------------------------------------------------------------------------
double XmGridTraceImpl::StillSpeed() const
{
  return kStillFraction * std::max(m_peakSpeed1, m_peakSpeed2) * fabs(m_vectorMultiplier);
} // XmGridTraceImpl::StillSpeed
//------------------------------------------------------------------------------
/// \brief The step a trace begins with, for a seed moving at (a_vx, a_vy).
///
/// Sized so the first step covers at most the max change distance, which is a length the
/// caller chose in the grid's own units. A step fixed in time units cannot do that: 1.0 was
/// most of a window on an axis in days and one second of a window on an axis in seconds. A
/// still seed measures no speed of its own -- a field spinning up from rest is the usual case
/// -- so the fastest speed in the window stands in, which cannot overshoot whatever the seed
/// picks up during the step.
/// \param[in] a_vx The seed's x velocity, after the vector multiplier
/// \param[in] a_vy The seed's y velocity, after the vector multiplier
/// \param[in] a_stillSpeed The speed at or below which the field is still
/// \return The first step, in the time series' units
//------------------------------------------------------------------------------
double XmGridTraceImpl::FirstDeltaT(double a_vx, double a_vy, double a_stillSpeed) const
{
  if (m_initialDeltaTime > 0)
    return m_initialDeltaTime;
  if (m_maxChangeDistance <= 0)
    return kFallbackDeltaT; // no length to derive a step from
  double speed = sqrt(a_vx * a_vx + a_vy * a_vy);
  if (iIsStill(a_vx, a_vy, a_stillSpeed))
    speed = std::max(m_peakSpeed1, m_peakSpeed2) * fabs(m_vectorMultiplier);
  if (speed <= 0)
    return kFallbackDeltaT; // the field is still everywhere; any step finds that out
  return m_maxChangeDistance / speed;
} // XmGridTraceImpl::FirstDeltaT
//------------------------------------------------------------------------------
/// \brief Whether the field at a point is still at both loaded time steps.
///
/// If it is, it is still for the whole window: speed at a fixed point under linear time
/// interpolation is the length of a vector moving along a straight line, which is convex in
/// time and so never exceeds the larger of its two endpoint values.
///
/// Takes the two steps' vectors rather than a point because the lookup that found the field
/// still has them already (see GetVectorAtLocationAndTime). Looking the point up again cost
/// two to four more point-location searches on every step of a hold, and a cold start holds
/// every seed in a batch for its first several steps.
/// \param[in] a_atTime1 The field at the point at m_time1, before the vector multiplier
/// \param[in] a_atTime2 The field at the point at m_time2, before the vector multiplier
/// \param[in] a_stillSpeed The speed at or below which the field is still
/// \return true if the field is still at m_time1 and at m_time2
//------------------------------------------------------------------------------
bool XmGridTraceImpl::StillAtBothSteps(const Pt3d& a_atTime1,
                                       const Pt3d& a_atTime2,
                                       double a_stillSpeed) const
{
  return iIsStill(a_atTime1.x * m_vectorMultiplier, a_atTime1.y * m_vectorMultiplier,
                  a_stillSpeed) &&
         iIsStill(a_atTime2.x * m_vectorMultiplier, a_atTime2.y * m_vectorMultiplier,
                  a_stillSpeed);
} // XmGridTraceImpl::StillAtBothSteps
//------------------------------------------------------------------------------
/// \brief Whether an indexed seed is active at both loaded time steps.
///
/// A point seed is active if any cell around it is, a cell seed only if it is itself, by the
/// cell activity the field is looked up by (see iCellActivity). The lookup at the seed
/// mostly agrees on its own -- the search skips inactive triangles, so a point on an edge
/// shared with an inactive cell finds the active side -- but it judges the position, and a
/// cell's point mean can fall in a neighbour when the cell is not convex. Deciding by index
/// is what lets a caller know from its own activity which indices cannot trace.
/// \param[in] a_state The trace whose seed to judge
/// \return true if the seed may trace, which a seed placed at a position always may
//------------------------------------------------------------------------------
bool XmGridTraceImpl::SeedIsActive(const TraceState& a_state) const
{
  if (a_state.m_seedIdx < 0)
    return true;
  VecInt adjacentCells;
  if (a_state.m_seedLoc == DataLocationEnum::LOC_POINTS)
    m_ugrid->GetPointAdjacentCells(a_state.m_seedIdx, adjacentCells);
  else
    adjacentCells.assign(1, a_state.m_seedIdx);
  for (const std::vector<char>* cellActive : {&m_field1->m_cellActive, &m_field2->m_cellActive})
  {
    const bool anyActive =
      std::any_of(adjacentCells.begin(), adjacentCells.end(), [&](int a_cellIdx) {
        return a_cellIdx >= 0 && a_cellIdx < (int)cellActive->size() && (*cellActive)[a_cellIdx];
      });
    if (!anyActive)
      return false;
  }
  return true;
} // XmGridTraceImpl::SeedIsActive
//------------------------------------------------------------------------------
/// \brief Searches the field's own triangles for the grid's z at a point.
///
/// For a point the field was not looked up at. One it was looked up at takes its z from that
/// lookup instead (see GetVectorAtLocationAndTime); this searches the same triangles, the first
/// time step's, so it gives the z a lookup there would have.
/// \param[in] a_pt The point
/// \param[in] a_missZ The z to report if the search does not find a_pt
/// \return The z at a_pt, or a_missZ
//------------------------------------------------------------------------------
double XmGridTraceImpl::SearchSurfaceZ(const Pt3d& a_pt, double a_missZ) const
{
  XmTrianglePlace place;
  return FindPlace(a_pt, *m_field1, place) ? place.m_z : a_missZ;
} // XmGridTraceImpl::SearchSurfaceZ
//------------------------------------------------------------------------------
/// \brief The index of the grid's cells, made the first time it is asked for.
/// \return The index
//------------------------------------------------------------------------------
const std::shared_ptr<const XmCellIndex2d>& XmGridTraceImpl::CellIndex() const
{
  if (!m_cellIndex)
  {
    XMGT_COUNT_CELL_INDEX_BUILD();
    m_cellIndex = std::make_shared<const XmCellIndex2d>(m_ugrid);
  }
  return m_cellIndex;
} // XmGridTraceImpl::CellIndex
//------------------------------------------------------------------------------
/// \brief What finds triangles for one kind of data, made the first time it is asked for.
/// \param[in] a_dataLoc Where the data is. Any location but LOC_POINTS is on cells.
/// \return The finder
//------------------------------------------------------------------------------
XmTriangleFinder2d& XmGridTraceImpl::Finder(DataLocationEnum a_dataLoc) const
{
  std::unique_ptr<XmTriangleFinder2d>& finder =
    a_dataLoc == DataLocationEnum::LOC_POINTS ? m_pointDataFinder : m_cellDataFinder;
  if (!finder)
    finder = std::make_unique<XmTriangleFinder2d>(m_ugrid, CellIndex(), a_dataLoc);
  return *finder;
} // XmGridTraceImpl::Finder
//------------------------------------------------------------------------------
/// \brief Finds the triangle a point is in, among the ones a time step is interpolated over.
/// \param[in] a_pt The point
/// \param[in] a_field The time step
/// \param[out] a_place Where the point is, if the time step has a value there
/// \return false if it has none: the point is outside the grid or in an inactive cell
//------------------------------------------------------------------------------
bool XmGridTraceImpl::FindPlace(const Pt3d& a_pt,
                                const StepField& a_field,
                                XmTrianglePlace& a_place) const
{
  XMGT_COUNT_SEARCH(1);
  return Finder(a_field.m_scalarLoc).Find(a_pt, a_field.m_cellActive, a_place);
} // XmGridTraceImpl::FindPlace

//------------------------------------------------------------------------------
/// \brief Advances one trace as far as the currently loaded pair of time steps allows.
///
/// Starting a trace and resuming one differ only in the prologue: a fresh state has to
/// evaluate and record its seed, while a resumed one already carries a position, its
/// budgets, its step size and its previous velocity.
/// \param[in,out] a_state The trace to advance
//------------------------------------------------------------------------------
void XmGridTraceImpl::StepTrace(TraceState& a_state)
{
  if (iIsTerminal(a_state.m_exitReason))
    return;
  if (a_state.m_coasting)
  {
    RecordExit(a_state, CoastTrace(a_state));
    return;
  }

  const double ptTime = a_state.m_ptTime;
  Pt3d pt0 = a_state.m_pt, pt1;
  double deltaT = a_state.m_deltaT;
  double elapsedTime = a_state.m_elapsedTime;
  double distTraveled = a_state.m_distTraveled;
  double vx0 = a_state.m_vx, vy0 = a_state.m_vy, mag0 = a_state.m_mag;
  double vx1 = 0, vy1 = 0, mag1 = 0;
  bool bContinue = true;
  Pt3d vtkVec;
  Pt3d vtkVecAtTime1, vtkVecAtTime2; // the two loaded steps' fields at pt1, for the still test
  Pt3d vector;
  VecPt3d& outTrace = a_state.m_trace;
  VecDbl& outTimes = a_state.m_times;

  // Writes back everything the next call resumes from. Every exit from this function goes
  // through it, so there is no path that advances the trace without recording where it got to.
  auto saveProgress = [&]() {
    a_state.m_pt = pt0;
    a_state.m_deltaT = deltaT;
    a_state.m_elapsedTime = elapsedTime;
    a_state.m_distTraveled = distTraveled;
    a_state.m_vx = vx0;
    a_state.m_vy = vy0;
    a_state.m_mag = mag0;
  };
  auto stopWith = [&](XmGridTraceExitEnum a_reason) {
    saveProgress();
    RecordExit(a_state, a_reason);
  };
  // Past the grid's boundary there is no field to follow, so a trace that reaches it
  // coasts on from pt0 at (vx0, vy0) instead of ending there; see CoastTrace.
  auto coastOn = [&]() {
    saveProgress();
    a_state.m_coasting = true;
    RecordExit(a_state, CoastTrace(a_state));
  };

  if (!a_state.m_started)
  {
    outTrace.clear();
    outTimes.clear();
    if (ptTime > m_time2)
    {
      // The seed is released after the loaded window, so its field is not known yet. That is
      // the same situation the time step clamp below reports as WAITING, and it has to be
      // reported the same way here: EXTRACTION_FAILED is terminal (see iIsTerminal), so a
      // seed given a later release time than the current window would never start, even once
      // the time step covering it arrived. StartTraces takes a release time per seed
      // precisely so a batch can be staggered, which makes this a normal input, not an error.
      stopWith(GTEXIT_WAITING_FOR_TIME_STEP);
      return;
    }
    // Ensure extraction did not fail
    if (!GetVectorAtLocationAndTime(pt0, ptTime, vector, nullptr, nullptr, &pt0.z))
    {
      stopWith(GTEXIT_EXTRACTION_FAILED);
      return;
    }
    if (EQ_TOL(vector.x, XM_NODATA, 1) || EQ_TOL(vector.y, XM_NODATA, 1) || !SeedIsActive(a_state))
    {
      stopWith(GTEXIT_SEED_NOT_TRACEABLE);
      return;
    }

    outTrace.push_back(pt0);
    outTimes.push_back(ptTime);

    vx0 = vector.x * m_vectorMultiplier;
    vy0 = vector.y * m_vectorMultiplier;
    mag0 = sqrt(vector.x * vector.x + vector.y * vector.y);
    // Written here and nowhere else: this is the only point at which the field has been
    // evaluated at the seed itself. Taken from vector rather than aliasing mag0, which is
    // about to start advancing with the trace and picks up the vector multiplier on the way.
    a_state.m_seedMagnitude = sqrt(vector.x * vector.x + vector.y * vector.y);
    a_state.m_started = true;
  }

  const double stillSpeed = StillSpeed();
  // A trace with no step size yet gets its first one here, after the seed has been evaluated
  // because deriving it needs the seed's speed. That is a fresh trace, and one whose window
  // ended before it could step, which keeps the zero it came in with (see the time step clamp
  // below). Zero cannot be stepped with: a zero-length step moves nothing and changes no
  // velocity, so it satisfies none of the loop's exit tests -- not the clamps, which need
  // elapsedTime to advance, and not the subdivision tests, which compare a step against the
  // one before it and would see no change. The loop would spin forever.
  if (deltaT <= 0)
    deltaT = FirstDeltaT(vx0, vy0, stillSpeed);

  double maxAngleChange = cos(m_maxChangeDirectionInRadians);
  // Which reason the loop will stop with. Tracked explicitly rather than inferred afterwards:
  // several conditions in one iteration overwrite each other, and a later split can put the
  // trace back into motion after the time step clamp has already fired.
  XmGridTraceExitEnum stopReason = GTEXIT_WAITING_FOR_TIME_STEP;
  // Whether this iteration's step ends where the trace crosses the grid's boundary.
  // Voided by a split, like stopReason, since the shorter retry may not reach it.
  bool crossesBoundary = false;

  while (bContinue)
  {
    if (m_maxChangeDistance > 0)
    {
      // make sure deltaT is small enough to not go past the max dist. The still speed keeps
      // the cap finite for a particle at rest. It replaced max_change_distance * XM_ZERO_TOL,
      // a length where a squared speed belongs, which outweighed the particle's own speed
      // throughout a slow field and held every step far below max_change_distance.
      double d2 = m_maxChangeDistance * m_maxChangeDistance;
      double denom = (vx0 * vx0) + (vy0 * vy0) + (stillSpeed * stillSpeed);
      // Zero where there is no speed to cap against -- a particle at rest in a field of
      // zeros, or any field with a zero vector multiplier -- and where a real field underflows
      // to it. No step covers any distance at that speed, so leave deltaT alone instead of
      // leaning on the infinity the divide would hand back.
      if (denom > 0)
      {
        double dt = sqrt(d2 / denom);
        if (deltaT > dt)
          deltaT = dt;
      }
    }
    // If the change in DeltaT would push us beyond the time step, set it to hit the timestep
    if (elapsedTime + deltaT + ptTime > m_time2)
    {
      deltaT = m_time2 - elapsedTime - ptTime;
      if (deltaT <= 0)
      {
        // Nothing left in this window -- the trace is already sitting exactly on m_time2,
        // which is what a second ContinueTraces with no new data finds. Stop before stepping,
        // and put back the step size this call came in with: a zero-length step would append
        // nothing anyway, and persisting the zero is what used to leave the resumed trace
        // unable to advance at all. Restoring it is what makes a redundant ContinueTraces
        // genuinely do no useful work, rather than quietly changing the path that follows.
        deltaT = a_state.m_deltaT;
        stopWith(GTEXIT_WAITING_FOR_TIME_STEP);
        return;
      }
      bContinue = false; // This will be the last point traced in this window
      stopReason = GTEXIT_WAITING_FOR_TIME_STEP;
    }
    // If the change in delta time would push beyond the max tracing time, set it to hit max
    // tracing time
    if (m_maxTracingTime > 0 && (elapsedTime + deltaT) > m_maxTracingTime)
    {
      deltaT = m_maxTracingTime - elapsedTime;
      bContinue = false; // This will be the last point traced
      stopReason = GTEXIT_MAX_TRACING_TIME;
    }

    // compute candidate point
    pt1.x = pt0.x + deltaT * vx0;
    pt1.y = pt0.y + deltaT * vy0;

    if (!GetVectorAtLocationAndTime(pt1, ptTime + elapsedTime + deltaT, vtkVec, &vtkVecAtTime1,
                                    &vtkVecAtTime2, &pt1.z))
    {
      outTrace.clear();
      outTimes.clear();
      stopWith(GTEXIT_EXTRACTION_FAILED);
      return;
    }
    // if pt1 outside of domain, compute new deltaT to get to boundary
    if (EQ_TOL(vtkVec.x, XM_NODATA, 1) || EQ_TOL(vtkVec.y, XM_NODATA, 1))
    {
      // The extractor indexes the whole of the grid it is given, so it gets one of only the
      // cells that matter to this step, as triangles. Inactive cells are among them, which is
      // what tells stepping into one from leaving the grid.
      const std::shared_ptr<XmUGrid> nearby =
        iGridAlongStep(*m_ugrid, *CellIndex(), Finder(DataLocationEnum::LOC_POINTS), pt0, pt1);
      // DataLocationEnum is irrelevant here: only the extract locations are consumed below,
      // never the extracted values, so the dummy zero scalars the constructor installs do
      // not matter.
      const BSHP<XmUGrid2dPolylineDataExtractor> crossings =
        XmUGrid2dPolylineDataExtractor::New(nearby, DataLocationEnum::LOC_POINTS);
      crossings->SetPolyline({pt0, pt1});
      const VecPt3d points = crossings->GetExtractLocations();
      // The field has no value past the grid's boundary, and none in an inactive cell
      // either, but only an inactive cell ends the trace: past the boundary it coasts on.
      bool leavesGrid = false;
      const size_t leaveAt = FindWhereStepLeaves(
        points, *crossings->GetDataExtractor()->GetUGridTriangles(), leavesGrid);
      if (leavesGrid && iIsStill(vx0, vy0, stillSpeed))
      {
        // A particle held still by a calm field is not leaving: what is left of a still vector
        // is interpolation noise, and coasting on it would carry the particle off at that
        // speed for good, deaf to the field picking up. It holds where it is instead, as it
        // would inside the grid, and moves off when the field does.
        pt1 = pt0;
      }
      else if (leaveAt == 0)
      {
        // The step leaves where it starts, which happens when pt0 is already on the boundary
        // or on the edge of an inactive cell.
        if (leavesGrid)
          coastOn();
        else
          stopWith(GTEXIT_LEFT_GRID);
        return;
      }
      else
      {
        double segDist = Mdist(pt0.x, pt0.y, pt1.x, pt1.y);
        pt1 = points[leaveAt];
        double newSegDist = Mdist(pt0.x, pt0.y, pt1.x, pt1.y);
        deltaT *= (newSegDist / segDist);
        bContinue = false;
        stopReason = GTEXIT_LEFT_GRID; // superseded by coasting when crossesBoundary
        crossesBoundary = leavesGrid;
      }
      if (!GetVectorAtLocationAndTime(pt1, ptTime + elapsedTime + deltaT, vtkVec, &vtkVecAtTime1,
                                      &vtkVecAtTime2, &pt1.z) ||
          vtkVec.x == XM_NODATA || vtkVec.y == XM_NODATA)
      {
        stopWith(GTEXIT_EXTRACTION_FAILED);
        return;
      }
    }
    vx1 = vtkVec.x;
    vy1 = vtkVec.y;
    vx1 *= m_vectorMultiplier;
    vy1 *= m_vectorMultiplier;

    // The field has gone still under the particle. That ends the trace only if it is still
    // there at both loaded time steps, and so for the whole window (see StillAtBothSteps).
    // Otherwise the calm is passing -- most often a field spinning up from rest, which would
    // otherwise end every trace at its first step -- and the particle holds: the step is
    // accepted like any other, and the trace moves off again as the field picks up, or reaches
    // the end of the window and waits for the next time step. It does not wait mid-window: a
    // resumed trace restarts from where it stopped, and the rest of this window would be lost.
    // A step that crosses the grid's boundary is the exception: the trace coasts on at
    // the velocity the step was taken with, so a calm where it crosses does not stop it.
    const bool still1 = iIsStill(vx1, vy1, stillSpeed);
    if (still1 && !crossesBoundary && StillAtBothSteps(vtkVecAtTime1, vtkVecAtTime2, stillSpeed))
    {
      outTrace.push_back(pt1);
      outTimes.push_back(ptTime + elapsedTime + deltaT);
      pt0 = pt1;
      elapsedTime += deltaT;
      stopWith(GTEXIT_ZERO_VELOCITY);
      return;
    }
    bool bSplit = false;

    mag1 = sqrt(vx1 * vx1 + vy1 * vy1);

    // do we subdivide?

    if (!bSplit && m_maxChangeVelocity > 0)
    {
      double changeVel = fabs(mag1 - mag0);
      if (changeVel > m_maxChangeVelocity)
        bSplit = true;
    }
    // A still velocity has no meaningful direction -- what is left of it is interpolation
    // noise -- so turning towards or away from one is not a change of direction to resolve.
    if (!bSplit && m_maxChangeDirectionInRadians > 0 && !still1 &&
        !iIsStill(vx0, vy0, stillSpeed))
    {
      double dir = iGetDirAsCosTheta(vx0, vy0, vx1, vy1);
      if (dir < maxAngleChange)
        bSplit = true;
    }
    if (bSplit)
    {
      // A split puts the trace back in motion, so any stop decided earlier in this iteration
      // is void -- including the time step clamp, which is why resumability cannot be read
      // off the loop's final state without this.
      bContinue = true;
      stopReason = GTEXIT_WAITING_FOR_TIME_STEP;
      crossesBoundary = false;
      deltaT /= 2;
      if (m_minDeltaTime > 0 && deltaT < m_minDeltaTime)
      {
        // done, exit
        bContinue = false;
        stopReason = GTEXIT_MIN_DELTA_TIME;
      }
    }
    else
    {
      double segDist = Mdist(pt0.x, pt0.y, pt1.x, pt1.y);
      distTraveled += segDist;
      if (m_maxTracingDistance > 0 && distTraveled > m_maxTracingDistance)
      {
        // because our last point exceeded the exitDistance
        // find this point by linear calculations
        double distancePast = distTraveled - m_maxTracingDistance;
        double perc = distancePast / segDist;
        Pt3d newPt;
        newPt.x = (pt0.x * perc) + (pt1.x * (1 - perc));
        newPt.y = (pt0.y * perc) + (pt1.y * (1 - perc));
        // Searched for rather than interpolated between pt0 and pt1: the step can cross
        // triangle edges, and the surface bends at every one. The field was never looked up
        // here, so there is no lookup z to reuse. The interpolation is only for a miss, where
        // the step cuts across an inactive cell or a bay of the boundary, which the search
        // skips; both ends are on the surface, so it is the nearest answer left.
        newPt.z = SearchSurfaceZ(newPt, (pt0.z * perc) + (pt1.z * (1 - perc)));

        distTraveled = m_maxTracingDistance;
        outTrace.push_back(newPt);
        outTimes.push_back(ptTime + elapsedTime + deltaT * perc);
        pt0 = newPt;
        elapsedTime += deltaT * perc;
        stopWith(GTEXIT_MAX_TRACING_DISTANCE);
        return;
      }

      // add new pt if not identical to last -- and push its time only when the point is
      // pushed. The time push used to be unconditional, so a step shorter than XM_ZERO_TOL
      // left the times array one longer and silently misaligned every later pair, which a
      // caller reading them as parallel arrays cannot detect.
      const bool moved = outTrace.empty() || !EQ_TOL(pt1.x, outTrace.back().x, XM_ZERO_TOL) ||
                         !EQ_TOL(pt1.y, outTrace.back().y, XM_ZERO_TOL);
      pt0 = pt1;
      elapsedTime += deltaT;
      // A step that reached the boundary keeps the velocity it was taken with, which the trace
      // coasts on at: the coast then continues this step in a straight line.
      if (!crossesBoundary)
      {
        vx0 = vx1;
        vy0 = vy1;
        mag0 = mag1;
      }
      deltaT *= 1.2;
      if (moved)
      {
        outTrace.push_back(pt1);
        outTimes.push_back(ptTime + elapsedTime);
      }
    }
  } // while ()
  if (crossesBoundary)
  {
    coastOn();
    return;
  }
  stopWith(stopReason);
} // XmGridTraceImpl::StepTrace
//------------------------------------------------------------------------------
/// \brief Carries a trace that has crossed the grid's boundary on in a straight line.
///
/// Past the boundary there is no field, so the trace keeps the velocity it crossed with --
/// that of the step that reached the boundary -- and so continues that step without a bend.
/// Nothing can change the velocity out here, so each call adds a single segment, ending where
/// the first of the budgets or the loaded window runs out. The window still applies because
/// it is all that bounds a trace given no budgets: a coasting trace waits for the next time
/// step like any other, and resumes along the same line.
///
/// It never looks the grid up again, so it does not follow the field if its line passes back
/// over the grid -- across a bay, or the far shore of an island it reached -- and it keeps the
/// z of the crossing, there being no surface to lay it on.
/// \param[in,out] a_state The coasting trace
/// \return Why it stopped
//------------------------------------------------------------------------------
XmGridTraceExitEnum XmGridTraceImpl::CoastTrace(TraceState& a_state) const
{
  const double speed = sqrt(a_state.m_vx * a_state.m_vx + a_state.m_vy * a_state.m_vy);
  if (speed <= 0)
    return GTEXIT_ZERO_VELOCITY; // unreachable: the step that crossed the boundary moved
  const double unbounded = std::numeric_limits<double>::infinity();
  const double toWindowEnd = m_time2 - a_state.m_ptTime - a_state.m_elapsedTime;
  const double toMaxTime =
    m_maxTracingTime > 0 ? m_maxTracingTime - a_state.m_elapsedTime : unbounded;
  const double toMaxDistance =
    m_maxTracingDistance > 0 ? (m_maxTracingDistance - a_state.m_distTraveled) / speed : unbounded;
  const double deltaT = std::min({toWindowEnd, toMaxTime, toMaxDistance});
  // A budget that runs out at the end of the window ends the trace: waiting would only
  // resume it with nothing left to spend. The same order as StepTrace's, distance first.
  XmGridTraceExitEnum reason = GTEXIT_WAITING_FOR_TIME_STEP;
  if (toMaxDistance <= deltaT)
    reason = GTEXIT_MAX_TRACING_DISTANCE;
  else if (toMaxTime <= deltaT)
    reason = GTEXIT_MAX_TRACING_TIME;
  if (deltaT <= 0)
    return reason; // nothing left to coast; a redundant ContinueTraces lands here

  a_state.m_pt.x += a_state.m_vx * deltaT;
  a_state.m_pt.y += a_state.m_vy * deltaT;
  a_state.m_elapsedTime += deltaT;
  a_state.m_distTraveled = reason == GTEXIT_MAX_TRACING_DISTANCE
                             ? m_maxTracingDistance
                             : a_state.m_distTraveled + speed * deltaT;
  a_state.m_trace.push_back(a_state.m_pt);
  a_state.m_times.push_back(a_state.m_ptTime + a_state.m_elapsedTime);
  return reason;
} // XmGridTraceImpl::CoastTrace
//------------------------------------------------------------------------------
/// \brief Finds where a step whose end has no field first leaves the field.
///
/// Each piece of the step between two of a_points lies in a single triangle or wholly
/// outside the grid, so the middle of a piece speaks for all of it. The first piece with no
/// field is where the step leaves: across the grid's boundary when it lies outside
/// a_triangles -- which cover every cell the step could touch, whatever its activity, and
/// nothing else, so a hole in the grid is outside them just as the grid's surroundings are --
/// and into an inactive cell otherwise. The step's end alone cannot tell: a step can cross a
/// dry cell on the boundary on its way out, or leave across a bay and end in a dry cell
/// beyond it.
/// \param[in] a_points The step's start, every triangle edge it crosses, and its end, in
///            order, as an XmUGrid2dPolylineDataExtractor returns them
/// \param[in] a_triangles The triangles of the cells the step could touch
/// \param[out] a_leavesGrid Whether the step leaves across the grid's boundary
/// \return The index in a_points of where the step leaves; zero when it leaves at its start
//------------------------------------------------------------------------------
size_t XmGridTraceImpl::FindWhereStepLeaves(const VecPt3d& a_points,
                                            XmUGridTriangles2d& a_triangles,
                                            bool& a_leavesGrid) const
{
  Pt3d vec;
  VecInt idxs;
  VecDbl weights;
  for (size_t i = 0; i + 1 < a_points.size(); ++i)
  {
    const Pt3d& a = a_points[i];
    const Pt3d& b = a_points[i + 1];
    if (EQ_TOL(a.x, b.x, XM_ZERO_TOL) && EQ_TOL(a.y, b.y, XM_ZERO_TOL))
      continue; // the same crossing twice, as at a vertex; no piece between them
    const Pt3d middle((a.x + b.x) / 2, (a.y + b.y) / 2, 0);
    a_leavesGrid = a_triangles.GetIntersectedCell(middle, idxs, weights) < 0;
    XMGT_COUNT_SEARCH(1);
    if (a_leavesGrid)
      return i;
    // Whether there is a field does not depend on when: the lookup reports none wherever
    // either loaded time step has none, whatever the time (see GetVectorAtLocationAndTime).
    if (!GetVectorAtLocationAndTime(middle, m_time1, vec) ||
        EQ_TOL(vec.x, XM_NODATA, 1) || EQ_TOL(vec.y, XM_NODATA, 1))
      return i;
  }
  // Every piece has a field although the step's end does not, which leaves only its end to
  // go by: it ends on an edge the pieces' middles cannot see past.
  XM_LOG(xmlog::error, "Gridtracer failed to find where a step leaves the grid's field.");
  a_leavesGrid = a_triangles.GetIntersectedCell(a_points.back(), idxs, weights) < 0;
  XMGT_COUNT_SEARCH(1);
  return a_points.size() > 1 ? a_points.size() - 2 : 0;
} // XmGridTraceImpl::FindWhereStepLeaves
//------------------------------------------------------------------------------
/// \brief Records why a trace stopped, on the trace and as the tracer's last exit.
/// \param[in,out] a_state The trace
/// \param[in] a_reason Why it stopped, or that it is waiting
//------------------------------------------------------------------------------
void XmGridTraceImpl::RecordExit(TraceState& a_state, XmGridTraceExitEnum a_reason)
{
  a_state.m_exitReason = a_reason;
  m_exitReason = a_reason;
  m_exitMessage = XmGridTraceExitReasonToString(a_reason);
} // XmGridTraceImpl::RecordExit
//------------------------------------------------------------------------------
/// \brief Runs the Grid Trace for a point against the currently loaded time steps
/// \param[in] a_pt The starting point of the trace
/// \param[in] a_ptTime The starting time of the trace
/// \param[out] a_outTrace the resultant positions at each step
/// \param[out] a_outTimes the resultant times at each step
//------------------------------------------------------------------------------
void XmGridTraceImpl::TracePoint(const Pt3d& a_pt,
                                 const double& a_ptTime,
                                 VecPt3d& a_outTrace,
                                 VecDbl& a_outTimes)
{
  TraceState state;
  state.m_pt = a_pt;
  state.m_ptTime = a_ptTime;
  StepTrace(state);
  a_outTrace.swap(state.m_trace);
  a_outTimes.swap(state.m_times);
} // XmGridTraceImpl::TracePoint
//------------------------------------------------------------------------------
/// \brief Begins tracing a batch of seeds against the currently loaded time steps
/// \param[in] a_pts The starting point of each trace
/// \param[in] a_ptTimes The starting time of each trace; must be one per point
//------------------------------------------------------------------------------
void XmGridTraceImpl::StartTraces(const VecPt3d& a_pts, const VecDbl& a_ptTimes)
{
  m_batch.clear();
  if (a_pts.size() != a_ptTimes.size())
  {
    // Refusing the whole batch rather than seeding the common prefix: a caller that
    // mismatched these has a bug, and a partial batch would let it go unnoticed.
    XM_LOG(xmlog::error, "Gridtracer: StartTraces needs one start time per point.");
    return;
  }
  m_batch.resize(a_pts.size());
  for (size_t i = 0; i < a_pts.size(); ++i)
  {
    m_batch[i].m_pt = a_pts[i];
    m_batch[i].m_ptTime = a_ptTimes[i];
  }
} // XmGridTraceImpl::StartTraces
//------------------------------------------------------------------------------
/// \brief Begins tracing a batch seeded at grid points or cells
/// \param[in] a_indices The point or cell of each seed
/// \param[in] a_indexLoc LOC_POINTS for point indices, LOC_CELLS for cell indices
/// \param[in] a_ptTimes The starting time of each trace, one per index
/// \return false if the batch was refused, leaving no batch in flight
//------------------------------------------------------------------------------
bool XmGridTraceImpl::StartTracesAtIndices(const VecInt& a_indices,
                                           DataLocationEnum a_indexLoc,
                                           const VecDbl& a_ptTimes)
{
  m_batch.clear();
  // Refused whole, as StartTraces refuses mismatched times: each of these is a caller bug,
  // and seeding what could be seeded would let it go unnoticed.
  int indexCount = 0;
  if (a_indexLoc == DataLocationEnum::LOC_POINTS)
    indexCount = m_ugrid->GetPointCount();
  else if (a_indexLoc == DataLocationEnum::LOC_CELLS)
    indexCount = m_ugrid->GetCellCount();
  else
  {
    XM_LOG(xmlog::error, "Gridtracer: StartTracesAtIndices needs point or cell indices.");
    return false;
  }
  if (a_indices.size() != a_ptTimes.size())
  {
    XM_LOG(xmlog::error, "Gridtracer: StartTracesAtIndices needs one start time per index.");
    return false;
  }
  if (std::any_of(a_indices.begin(), a_indices.end(),
                  [&](int a_idx) { return a_idx < 0 || a_idx >= indexCount; }))
  {
    XM_LOG(xmlog::error, "Gridtracer: StartTracesAtIndices was given an index outside the grid.");
    return false;
  }

  m_batch.resize(a_indices.size());
  VecInt cellPoints;
  for (size_t i = 0; i < a_indices.size(); ++i)
  {
    TraceState& state = m_batch[i];
    state.m_seedIdx = a_indices[i];
    state.m_seedLoc = a_indexLoc;
    state.m_ptTime = a_ptTimes[i];
    if (a_indexLoc == DataLocationEnum::LOC_POINTS)
    {
      state.m_pt = m_ugrid->GetPointLocation(state.m_seedIdx);
      continue;
    }
    // The mean of the cell's points, which is where a display drawing one glyph per cell puts
    // it. z is replaced by the surface's when the seed is recorded.
    m_ugrid->GetCellPoints(state.m_seedIdx, cellPoints);
    if (cellPoints.empty())
    {
      // A cell with no points has no position at all, so it cannot be looked up; this is
      // what a lookup outside the grid would have reported.
      state.m_exitReason = GTEXIT_SEED_NOT_TRACEABLE;
      continue;
    }
    for (int pointIdx : cellPoints)
      state.m_pt += m_ugrid->GetPointLocation(pointIdx);
    state.m_pt /= (double)cellPoints.size();
  }
  return true;
} // XmGridTraceImpl::StartTracesAtIndices
//------------------------------------------------------------------------------
/// \brief Advances every unfinished trace as far as the loaded time steps allow
/// \return How many traces are waiting on a later time step
//------------------------------------------------------------------------------
int XmGridTraceImpl::ContinueTraces()
{
  int waiting = 0;
  for (auto& state : m_batch)
  {
    StepTrace(state); // returns immediately for traces that are already finished
    if (state.m_exitReason == GTEXIT_WAITING_FOR_TIME_STEP)
      ++waiting;
  }
  return waiting;
} // XmGridTraceImpl::ContinueTraces
//------------------------------------------------------------------------------
/// \brief Copies out the batch traced so far
/// \param[out] a_outTraces The positions of each trace, one entry per seed
/// \param[out] a_outTimes The times of each trace, parallel to a_outTraces
/// \param[out] a_outExitReasons Why each trace stopped, one entry per seed
//------------------------------------------------------------------------------
void XmGridTraceImpl::GetTraceResults(std::vector<VecPt3d>& a_outTraces,
                                      std::vector<VecDbl>& a_outTimes,
                                      std::vector<XmGridTraceExitEnum>& a_outExitReasons) const
{
  a_outTraces.clear();
  a_outTimes.clear();
  a_outExitReasons.clear();
  a_outTraces.reserve(m_batch.size());
  a_outTimes.reserve(m_batch.size());
  a_outExitReasons.reserve(m_batch.size());
  for (const auto& state : m_batch)
  {
    a_outTraces.push_back(state.m_trace);
    a_outTimes.push_back(state.m_times);
    a_outExitReasons.push_back(state.m_exitReason);
  }
} // XmGridTraceImpl::GetTraceResults
//------------------------------------------------------------------------------
/// \brief Copies out the speed of the field at each seed of the batch when it was released
/// \param[out] a_outMagnitudes The seed speeds, one entry per seed; XM_NODATA for a seed the
///             tracer never evaluated
//------------------------------------------------------------------------------
void XmGridTraceImpl::GetSeedMagnitudes(VecDbl& a_outMagnitudes) const
{
  a_outMagnitudes.clear();
  a_outMagnitudes.reserve(m_batch.size());
  for (const auto& state : m_batch)
    a_outMagnitudes.push_back(state.m_seedMagnitude);
} // XmGridTraceImpl::GetSeedMagnitudes
//------------------------------------------------------------------------------
/// \brief Returns the velocity scalar for a given point and time
/// \param[in] a_pt The point
/// \param[in] a_currentTime The time at extraction
/// \param[out] a_data the resultant velocity scalar
/// \param[out] a_atTime1 If given, the first time step's vector at a_pt, before blending --
/// what a_data would be at m_time1. Written only when a_data is not no-data.
/// \param[out] a_atTime2 If given, the second time step's vector at a_pt, likewise
/// \param[out] a_lookupZ If given, the grid's z at a_pt, likewise: interpolated in the first
/// time step's triangle with the weights its vector was. It is the z of every traced
/// position the field is looked up at. Cell-located data is triangulated as the centroid fan
/// a display draws; point-located data is ear cut through the grid's own points, so the z
/// comes from the points the vector does, and costs no search of its own. It may point at
/// a_pt.z, as it does from every caller that passes one: a_pt is read only in the searches,
/// before this is written.
//------------------------------------------------------------------------------
bool XmGridTraceImpl::GetVectorAtLocationAndTime(const xms::Pt3d& a_pt,
                                                 double a_currentTime,
                                                 xms::Pt3d& a_data,
                                                 xms::Pt3d* a_atTime1,
                                                 xms::Pt3d* a_atTime2,
                                                 double* a_lookupZ) const
{
  if (!m_field1 || !m_field2)
  {
    // Two time steps are required, and only one or none has been supplied.
    XM_LOG(xmlog::error, "Gridtracer: two time steps must be added before tracing.");
    return false;
  }

  // One search per time step, or one for both when a point is in the same place in both: the
  // weights serve for the x, the y and the grid's z alike.
  Pt2f vector1(XM_NODATA), vector2(XM_NODATA);
  XmTrianglePlace place1;
  const bool found1 = FindPlace(a_pt, *m_field1, place1);
  if (found1)
    vector1 = iVectorAtPlace(*m_ugrid, *m_field1, place1, m_adjacentCells);
  if (m_sharedAcrossTime)
  {
    if (found1)
      vector2 = iVectorAtPlace(*m_ugrid, *m_field2, place1, m_adjacentCells);
  }
  else
  {
    XmTrianglePlace place2;
    if (FindPlace(a_pt, *m_field2, place2))
      vector2 = iVectorAtPlace(*m_ugrid, *m_field2, place2, m_adjacentCells);
  }

  if (a_currentTime < m_time1 - XM_ZERO_TOL)
  {
    XM_LOG(xmlog::warning, "Gridtracer: The given time is before the first time step.");
    a_currentTime = m_time1;
  }
  // A location outside the grid or in an inactive cell in *either* bracketing timestep has no
  // usable velocity, and the sentinel must be propagated rather than weighted: blending
  // XM_NODATA (-9999999) against a real value produces something like -999999.9, which is
  // neither no-data nor meaningful, and every caller tests for XM_NODATA exactly. Returning
  // true is correct -- extraction succeeded, and no-data is the answer.
  if (EQ_TOL(vector1.x, XM_NODATA, 1) || EQ_TOL(vector1.y, XM_NODATA, 1) ||
      EQ_TOL(vector2.x, XM_NODATA, 1) || EQ_TOL(vector2.y, XM_NODATA, 1))
  {
    a_data.x = XM_NODATA;
    a_data.y = XM_NODATA;
    return true;
  }

  double totalTime = fabs(m_time1 - m_time2);
  // Each timestep is weighted by its *closeness* to the current time, so the distance from
  // one timestep is the weight of the other: at a_currentTime == m_time1 the field is
  // entirely timestep 1's. Weighting each timestep by its own distance instead -- which is
  // what this did until the weights were swapped -- inverts the interpolation, advecting a
  // particle released at m_time1 entirely by the field at m_time2.
  double weight1 = fabs(a_currentTime - m_time2) / totalTime;
  double weight2 = fabs(a_currentTime - m_time1) / totalTime;
  a_data.x = vector1.x * weight1 + vector2.x * weight2;
  a_data.y = vector1.y * weight1 + vector2.y * weight2;
  // The unblended values the blend was made from. They are what interpolating at either
  // step's own time returns -- one weight is exactly 1 there and the other exactly 0 -- without
  // searching for a_pt again.
  if (a_atTime1)
    *a_atTime1 = Pt3d(vector1.x, vector1.y, 0.0);
  if (a_atTime2)
    *a_atTime2 = Pt3d(vector2.x, vector2.y, 0.0);
  if (a_lookupZ)
    *a_lookupZ = place1.m_z;
  return true;
} // XmGridTraceImpl::GetVectorAtLocationAndTime
//------------------------------------------------------------------------------
/// \brief The field at each of a set of points that has one, without tracing any of them
/// \param[in] a_pts The points to sample
/// \param[in] a_time The time to sample at, blended between the two loaded steps
/// \param[out] a_outPts The points that had a value, a subset of a_pts in the order given
/// \param[out] a_outVectors The field at each, parallel to a_outPts
//------------------------------------------------------------------------------
void XmGridTraceImpl::SampleVectors(const VecPt3d& a_pts,
                                    double a_time,
                                    VecPt3d& a_outPts,
                                    VecPt3d& a_outVectors) const
{
  // Only the points that resolved come back, each beside its own vector, so the caller has
  // position-paired output and never sees a sentinel. A lattice covering a view is mostly
  // outside the grid or over inactive cells -- reporting those as no-data would hand every
  // caller the same filtering step, and one that forgot it would size a glyph by XM_NODATA.
  a_outPts.clear();
  a_outVectors.clear();
  a_outPts.reserve(a_pts.size());
  a_outVectors.reserve(a_pts.size());

  // Clamped to the loaded window, once for the batch rather than once per point. The blend
  // weights each step by its distance from the *other*, which sums to one only inside the
  // window: at a time of 20 with steps at 0 and 10 the weights are 1 and 2, so a field of 1
  // and 3 reports 7 -- not the 5 an extrapolation would give, and not flagged as anything.
  // Tracing never reached that arithmetic, because StepTrace refuses a seed released past
  // m_time2 and clamps every step to it; this is the first entry point handed a bare time,
  // and a display clock running ahead of a lagging window hands it one routinely.
  //
  // Clamping rather than dropping the point matches what a trace does with the same time --
  // it stops at m_time2 and waits there -- so the glyphs hold the last known field instead
  // of emptying mid-animation. Doing it here rather than in GetVectorAtLocationAndTime also
  // keeps that function's low-side warning from firing once per lattice point.
  if (a_time < m_time1)
    a_time = m_time1;
  else if (a_time > m_time2)
    a_time = m_time2;

  for (size_t i = 0; i < a_pts.size(); ++i)
  {
    Pt3d vector(0.0, 0.0, 0.0);
    // The only false return is the refusal to run with fewer than two time steps, which
    // cannot vary across a batch. Stopping on it drops the rest and logs the reason once,
    // rather than once per point.
    if (!GetVectorAtLocationAndTime(a_pts[i], a_time, vector))
      return;
    // The sentinel is answered here rather than passed on: a point outside the grid, in an
    // inactive cell, or missing from either bracketing step simply is not in the output.
    //
    // Non-finite is tested beside it because the sentinel test alone does not catch it --
    // EQ_TOL(NaN, XM_NODATA, 1) is false, so a NaN would be reported as a measured field.
    // Two routes reach one, both from the caller: a NaN a_time passes the clamp above
    // untouched, since NaN compares false against either bound; and two steps loaded at the
    // same time make totalTime zero, so the blend weights are 0/0. Testing the result rather
    // than either cause covers both, and whatever else divides by that window later.
    if (EQ_TOL(vector.x, XM_NODATA, 1) || EQ_TOL(vector.y, XM_NODATA, 1) ||
        !std::isfinite(vector.x) || !std::isfinite(vector.y))
      continue;
    a_outPts.push_back(a_pts[i]);
    // z explicitly, not copied: GetVectorAtLocationAndTime writes x and y and leaves z
    // as it found it.
    a_outVectors.push_back(Pt3d(vector.x, vector.y, 0.0));
  }
} // XmGridTraceImpl::SampleVectors
} // namespace {}
////////////////////////////////////////////////////////////////////////////////
/// \class XmGridTrace
/// \brief Traces points in an XmUGrid following a vector dataset
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
/// \brief Empty constructer for abstract class
//------------------------------------------------------------------------------
XmGridTrace::XmGridTrace()
{
} // XmGridTrace::XmGridTrace
//------------------------------------------------------------------------------
/// \brief Empty destructer for abstract class
//------------------------------------------------------------------------------
XmGridTrace::~XmGridTrace()
{
} // XmGridTrace::~XmGridTrace
//------------------------------------------------------------------------------
/// \brief Construct from a new XmGridTrace using a UGrid.
/// \param[in] a_ugrid The UGrid to construct a grid trace for
/// \return a boost shared pointer to an XmGridTrace
//------------------------------------------------------------------------------
BSHP<XmGridTrace> XmGridTrace::New(std::shared_ptr<XmUGrid> a_ugrid)
{
  return BSHP<XmGridTraceImpl>(new XmGridTraceImpl(a_ugrid));
} // XmGridTrace::New
//------------------------------------------------------------------------------
/// \brief Returns a human-readable description of an exit reason.
/// \param[in] a_reason The exit reason
/// \return a description suitable for a log or a tooltip
//------------------------------------------------------------------------------
const char* XmGridTraceExitReasonToString(XmGridTraceExitEnum a_reason)
{
  switch (a_reason)
  {
  case GTEXIT_NOT_STARTED:
    return "Trace has not started.";
  case GTEXIT_WAITING_FOR_TIME_STEP:
    return "Trace reached the second time step and is waiting for a later one.";
  case GTEXIT_MAX_TRACING_TIME:
    return "Exceeded or reached max tracing time.";
  case GTEXIT_MAX_TRACING_DISTANCE:
    return "Point has reached or exceeded the max tracing distance.";
  case GTEXIT_LEFT_GRID:
    return "Point has traveled into an inactive cell.";
  case GTEXIT_ZERO_VELOCITY:
    return "Velocity has gone to zero.";
  case GTEXIT_MIN_DELTA_TIME:
    return "Delta time was less than min delta time.";
  case GTEXIT_SEED_NOT_TRACEABLE:
    return "Point does not start inside an active cell.";
  case GTEXIT_EXTRACTION_FAILED:
    return "Error occurred while extracting a vector.";
  }
  return "Unknown exit reason.";
} // XmGridTraceExitReasonToString

} // namespace xms
#ifdef CXX_TEST
#include <xmsgridtrace/gridtrace/XmGridTrace.t.h>

#include <chrono>
#include <cstdlib>
#include <functional>
#include <iomanip>
#include <iostream>
#include <algorithm>
#include <map>
#include <random>
#include <tuple>

#include <xmscore/testing/TestTools.h>
#include <xmsgrid/ugrid/XmUGrid.h>

using namespace xms;
namespace
{
//------------------------------------------------------------------------------
/// \brief The unit square split into two triangles, the grid most of these tests run on.
///
///  3----2
///  | 1 /|
///  |  / |
///  | /  |
///  |/ 0 |
///  0----1
/// \return The grid
//------------------------------------------------------------------------------
std::shared_ptr<XmUGrid> iCreateTwoTriangleUGrid()
{
  VecPt3d points = {{0, 0, 0}, {1, 0, 0}, {1, 1, 0}, {0, 1, 0}};
  VecInt cells = {XMU_TRIANGLE, 3, 0, 1, 2, XMU_TRIANGLE, 3, 2, 3, 0};
  return XmUGrid::New(points, cells);
} // iCreateTwoTriangleUGrid
//------------------------------------------------------------------------------
/// \brief A distorted grid of quads and triangles with holes in it, far from the origin as a
///        projected one is.
/// \param[in] a_side How many cells it has a side, about, each about 1 by 1
/// \param[in,out] a_random Decides the distortion and which cells are what
/// \return The grid
//------------------------------------------------------------------------------
std::shared_ptr<XmUGrid> iDistortedGrid(int a_side, std::mt19937& a_random)
{
  std::uniform_real_distribution<double> unit(0, 1);
  VecPt3d points;
  VecInt cells;
  for (int row = 0; row <= a_side; ++row)
  {
    for (int column = 0; column <= a_side; ++column)
    {
      const double dx = .5 * (unit(a_random) - .5), dy = .5 * (unit(a_random) - .5);
      points.push_back({500000 + column + dx, 4000000 + row + dy, unit(a_random)});
      const double kind = unit(a_random);
      if (row == 0 || column == 0 || kind < .08)
        continue; // no cell, or a hole
      const int ne = row * (a_side + 1) + column;
      const int nw = ne - 1, se = ne - a_side - 1, sw = se - 1;
      if (kind < .6)
        cells.insert(cells.end(), {XMU_QUAD, 4, sw, se, ne, nw});
      else
        cells.insert(cells.end(), {XMU_TRIANGLE, 3, sw, se, ne, XMU_TRIANGLE, 3, sw, ne, nw});
    }
  }
  return XmUGrid::New(points, cells);
} // iDistortedGrid
//------------------------------------------------------------------------------
/// \brief Returns a tracer for a default cell
/// \param[out] a_tracer The tracer for a default cell
//------------------------------------------------------------------------------
void iCreateDefaultSingleCell(BSHP<XmGridTrace>& a_tracer)
{
  std::shared_ptr<XmUGrid> ugrid = iCreateTwoTriangleUGrid();
  a_tracer = XmGridTrace::New(ugrid);
  const double vm = 1;
  a_tracer->SetVectorMultiplier(vm);
  TS_ASSERT_EQUALS(a_tracer->GetVectorMultiplier(), vm);

  const double tt = 100;
  a_tracer->SetMaxTracingTime(tt);
  TS_ASSERT_EQUALS(a_tracer->GetMaxTracingTime(), tt);

  const double td = 100;
  a_tracer->SetMaxTracingDistance(td);
  TS_ASSERT_EQUALS(a_tracer->GetMaxTracingDistance(), td);

  const double dt = .1;
  a_tracer->SetMinDeltaTime(dt);
  TS_ASSERT_EQUALS(a_tracer->GetMinDeltaTime(), dt);

  const double cd = 100;
  a_tracer->SetMaxChangeDistance(cd);
  TS_ASSERT_EQUALS(a_tracer->GetMaxChangeDistance(), cd);

  const double cv = 100;
  a_tracer->SetMaxChangeVelocity(cv);
  TS_ASSERT_EQUALS(a_tracer->GetMaxChangeVelocity(), cv);

  const double cdir = 1.5 * XM_PI;
  a_tracer->SetMaxChangeDirectionInRadians(cdir);
  TS_ASSERT_EQUALS(a_tracer->GetMaxChangeDirectionInRadians(), cdir);

  double time = 0;
  VecPt3d scalars = {{1, 1, 0}, {1, 1, 0}, {1, 1, 0}, {1, 1, 0}};
  DynBitset pointActivity;
  for (int i = 0; i < 4; ++i)
  {
    pointActivity.push_back(true);
  }
  a_tracer->AddGridScalarsAtTime(scalars, DataLocationEnum::LOC_POINTS, pointActivity,
                                 DataLocationEnum::LOC_POINTS, time);

  time = 10;
  // Uses exact same scalars/pointActivity
  a_tracer->AddGridScalarsAtTime(scalars, DataLocationEnum::LOC_POINTS, pointActivity,
                                 DataLocationEnum::LOC_POINTS, time);
} // iCreateDefaultSingleCell
//------------------------------------------------------------------------------
/// \brief Returns a tracer over the default grid with no time steps loaded
/// \param[out] a_tracer The tracer, holding the grid and nothing else
/// \param[out] a_activity Every point active, sized to the grid
///
/// iCreateDefaultSingleCell and iCreateDefaultTwoCell each load two time steps of their
/// own, which a test that chooses its own field or times then has to displace. This stops
/// short of that so such a test can start from an empty window.
//------------------------------------------------------------------------------
void iCreateBareDefaultGrid(BSHP<XmGridTrace>& a_tracer, DynBitset& a_activity)
{
  a_tracer = XmGridTrace::New(iCreateTwoTriangleUGrid());
  a_activity.clear();
  for (int i = 0; i < 4; ++i)
    a_activity.push_back(true);
} // iCreateBareDefaultGrid
//------------------------------------------------------------------------------
/// \brief Returns a tracer for two default cells
/// \param[out] a_tracer The tracer for two default cells
//------------------------------------------------------------------------------
void iCreateDefaultTwoCell(BSHP<XmGridTrace>& a_tracer)
{
  // clang-format off
    //      3========2========5
    //      |        |        |
    //      |        |        |
    //      |        |        |
    //      0--------1--------4
  // clang-format on

  VecPt3d points = {{0, 0, 0}, {1, 0, 0}, {1, 1, 0}, {0, 1, 0}, {2, 0, 0}, {2, 1, 0}};
  VecInt cells = {XMU_QUAD, 4, 0, 1, 2, 3, XMU_QUAD, 4, 1, 4, 5, 2};
  std::shared_ptr<XmUGrid> ugrid = XmUGrid::New(points, cells);
  a_tracer = XmGridTrace::New(ugrid);
  const double vm = 1;
  a_tracer->SetVectorMultiplier(vm);

  const double tt = 100;
  a_tracer->SetMaxTracingTime(tt);

  const double td = 100;
  a_tracer->SetMaxTracingDistance(td);

  const double dt = .1;
  a_tracer->SetMinDeltaTime(dt);

  const double cd = 100;
  a_tracer->SetMaxChangeDistance(cd);

  const double cv = 100;
  a_tracer->SetMaxChangeVelocity(cv);

  const double cdir = 1.5 * XM_PI;
  a_tracer->SetMaxChangeDirectionInRadians(cdir);

  double time = 0;
  VecPt3d scalars = {{.1, 0, 0}, {.2, 0, 0}};
  DynBitset pointActivity;
  for (int i = 0; i < 2; ++i)
  {
    pointActivity.push_back(true);
  }
  a_tracer->AddGridScalarsAtTime(scalars, DataLocationEnum::LOC_CELLS, pointActivity,
                                 DataLocationEnum::LOC_CELLS, time);

  time = 10;
  // Uses exact same scalars/pointActivity
  a_tracer->AddGridScalarsAtTime(scalars, DataLocationEnum::LOC_CELLS, pointActivity,
                                 DataLocationEnum::LOC_CELLS, time);
} // iCreateDefaultTwoCell

//------------------------------------------------------------------------------
/// \brief A structured quad grid plus its point locations, for the tracing benchmark.
/// The locations are kept alongside the ugrid so the velocity field can be evaluated
/// without depending on how the ugrid exposes its points.
//------------------------------------------------------------------------------
struct BenchmarkGrid
{
  std::shared_ptr<XmUGrid> m_ugrid; ///< the grid itself
  VecPt3d m_points;                 ///< grid point locations, in grid point order
};

//------------------------------------------------------------------------------
/// \brief Measurements from one benchmark batch.
//------------------------------------------------------------------------------
struct BenchmarkStats
{
  int m_seeds = 0;                          ///< seed points handed to TracePoint
  int m_traced = 0;                         ///< seeds that produced a usable (2+ point) polyline
  size_t m_tracePoints = 0;                 ///< total polyline points produced
  size_t m_searchCalls = 0;                 ///< point-location searches consumed
  double m_seconds = 0;                     ///< wall time of the traced batch, excluding setup
  std::map<std::string, int> m_exitReasons; ///< exit message -> count, over a sample
};

//------------------------------------------------------------------------------
/// \brief Builds a structured quad grid standing in for a real hydrodynamic mesh.
/// \param[in] a_cellsPerSide Number of cells along each axis
/// \param[in] a_length Length of the square domain along each axis
/// \return the grid and its point locations
//------------------------------------------------------------------------------
BenchmarkGrid iBuildBenchmarkGrid(int a_cellsPerSide, double a_length)
{
  const int ptsPerSide = a_cellsPerSide + 1;
  const double dx = a_length / a_cellsPerSide;
  BenchmarkGrid grid;
  grid.m_points.reserve((size_t)ptsPerSide * ptsPerSide);
  for (int j = 0; j < ptsPerSide; ++j)
  {
    for (int i = 0; i < ptsPerSide; ++i)
      grid.m_points.push_back({i * dx, j * dx, 0.0});
  }

  VecInt cells;
  cells.reserve((size_t)a_cellsPerSide * a_cellsPerSide * 6);
  for (int j = 0; j < a_cellsPerSide; ++j)
  {
    for (int i = 0; i < a_cellsPerSide; ++i)
    {
      const int p0 = j * ptsPerSide + i;
      cells.push_back(XMU_QUAD);
      cells.push_back(4);
      cells.push_back(p0);
      cells.push_back(p0 + 1);
      cells.push_back(p0 + ptsPerSide + 1);
      cells.push_back(p0 + ptsPerSide);
    }
  }
  grid.m_ugrid = XmUGrid::New(grid.m_points, cells);
  return grid;
} // iBuildBenchmarkGrid
//------------------------------------------------------------------------------
/// \brief Builds a rotating-plus-drifting velocity field over the grid points.
/// A vortex is used rather than a uniform field for two reasons: the curvature makes the
/// adaptive stepping subdivide the way it does on real flow, and the drift carries part
/// of the seed population off the grid so the out-of-domain exit path -- which builds a
/// polyline extractor per event -- is measured rather than assumed away.
/// \param[in] a_points Grid point locations
/// \param[in] a_omega Angular rate of the vortex; negative reverses the rotation
/// \param[in] a_drift Uniform velocity added in +x
/// \param[in] a_length Length of the square domain along each axis
/// \return velocity vectors, one per grid point
//------------------------------------------------------------------------------
VecPt3d iBenchmarkVectors(const VecPt3d& a_points, double a_omega, double a_drift, double a_length)
{
  const double cx = a_length / 2, cy = a_length / 2;
  VecPt3d vectors;
  vectors.reserve(a_points.size());
  for (const auto& pt : a_points)
    vectors.push_back({-a_omega * (pt.y - cy) + a_drift, a_omega * (pt.x - cx), 0.0});
  return vectors;
} // iBenchmarkVectors
//------------------------------------------------------------------------------
/// \brief Builds seed points scattered inside a rectangular band of the domain.
/// The scatter is driven by a fixed linear congruential generator rather than std::rand
/// so that reruns and different machines trace the identical seed set; a benchmark whose
/// input changes between runs cannot measure a delta.
/// \param[in] a_count Number of seeds
/// \param[in] a_lo Low corner of the band, on both axes
/// \param[in] a_hi High corner of the band, on both axes
/// \param[in] a_holeLo Low corner of a rectangular hole to reject seeds from
/// \param[in] a_holeHi High corner of the hole; pass a_holeHi <= a_holeLo for no hole
/// \return the seed points
//------------------------------------------------------------------------------
VecPt3d iBenchmarkSeeds(int a_count, double a_lo, double a_hi, double a_holeLo, double a_holeHi)
{
  unsigned int state = 12345u;
  auto nextUnit = [&state]() {
    state = state * 1664525u + 1013904223u;
    return (state >> 8) / 16777216.0;
  };

  VecPt3d seeds;
  seeds.reserve(a_count);
  while ((int)seeds.size() < a_count)
  {
    const double x = a_lo + nextUnit() * (a_hi - a_lo);
    const double y = a_lo + nextUnit() * (a_hi - a_lo);
    const bool inHole =
      a_holeHi > a_holeLo && x > a_holeLo && x < a_holeHi && y > a_holeLo && y < a_holeHi;
    if (!inHole)
      seeds.push_back({x, y, 0.0});
  }
  return seeds;
} // iBenchmarkSeeds
//------------------------------------------------------------------------------
/// \brief Traces every seed and measures the batch.
/// Timing covers only the TracePoint calls. The exit-reason histogram is gathered in a
/// separate untimed pass over a sample, because GetExitMessage returns a std::string by
/// value and a per-seed map insert would show up in a measurement this small.
/// \param[in] a_tracer The tracer, already loaded with two time steps
/// \param[in] a_seeds The seed points
/// \param[out] a_stats The measurements
//------------------------------------------------------------------------------
void iRunTraceBenchmark(BSHP<XmGridTrace>& a_tracer,
                        const VecPt3d& a_seeds,
                        BenchmarkStats& a_stats)
{
  a_stats = BenchmarkStats();
  a_stats.m_seeds = (int)a_seeds.size();

  VecPt3d trace;
  VecDbl times;
  g_searchCalls = 0;
  const auto start = std::chrono::steady_clock::now();
  for (const auto& seed : a_seeds)
  {
    a_tracer->TracePoint(seed, 0.0, trace, times);
    if (trace.size() > 1)
    {
      ++a_stats.m_traced;
      a_stats.m_tracePoints += trace.size();
    }
  }
  const auto end = std::chrono::steady_clock::now();
  a_stats.m_seconds = std::chrono::duration<double>(end - start).count();
  a_stats.m_searchCalls = g_searchCalls;

  const int sampleSize = std::min((int)a_seeds.size(), 1000);
  for (int i = 0; i < sampleSize; ++i)
  {
    a_tracer->TracePoint(a_seeds[i], 0.0, trace, times);
    a_stats.m_exitReasons[a_tracer->GetExitMessage()]++;
  }
} // iRunTraceBenchmark
//------------------------------------------------------------------------------
/// \brief Prints one benchmark batch in a form that can be pasted into a results table.
/// \param[in] a_label Which seed population this batch was
/// \param[in] a_stats The measurements
//------------------------------------------------------------------------------
void iReportTraceBenchmark(const char* a_label, const BenchmarkStats& a_stats)
{
  const double seeds = a_stats.m_seeds ? (double)a_stats.m_seeds : 1.0;
  const double usPerSeed = a_stats.m_seconds * 1e6 / seeds;
  const double searchesPerSeed = a_stats.m_searchCalls / seeds;
  const double usPerExtract =
    a_stats.m_searchCalls ? a_stats.m_seconds * 1e6 / a_stats.m_searchCalls : 0.0;
  const double ptsPerTrace =
    a_stats.m_traced ? (double)a_stats.m_tracePoints / a_stats.m_traced : 0.0;

  std::cout << std::fixed << std::setprecision(3) << "\n  [" << a_label
            << "] seeds=" << a_stats.m_seeds << " traced=" << a_stats.m_traced << "\n"
            << "    wall            " << a_stats.m_seconds * 1e3 << " ms\n"
            << "    per seed        " << usPerSeed << " us\n"
            << "    searches        " << a_stats.m_searchCalls << " (" << std::setprecision(1)
            << searchesPerSeed << "/seed, " << std::setprecision(3) << usPerExtract << " us/call)\n"
            << "    trace points    " << a_stats.m_tracePoints << " (" << std::setprecision(1)
            << ptsPerTrace << "/trace)\n"
            << "    exit reasons (sampled):\n";
  for (const auto& reason : a_stats.m_exitReasons)
    std::cout << "      " << std::setw(5) << reason.second << "  " << reason.first << "\n";
  std::cout << std::flush;
} // iReportTraceBenchmark
//------------------------------------------------------------------------------
/// \brief Reads a positive integer from the environment, or returns a fallback.
/// \param[in] a_name Environment variable name
/// \param[in] a_fallback Value to use when unset, unparseable, or not positive
/// \return the resolved value
//------------------------------------------------------------------------------
int iEnvInt(const char* a_name, int a_fallback)
{
  const char* raw = std::getenv(a_name);
  if (!raw)
    return a_fallback;
  const int value = std::atoi(raw);
  return value > 0 ? value : a_fallback;
} // iEnvInt
}
////////////////////////////////////////////////////////////////////////////////
/// \class XmGridTraceUnitTests
/// \brief Tests functionality of XmGridTrace
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
/// \brief test the basic functionality of trace point
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testBasicTracePoint()
{
  BSHP<XmGridTrace> tracer;
  iCreateDefaultSingleCell(tracer);

  VecPt3d outTrace;
  VecDbl outTimes;
  Pt3d startPoint = {.5, .5, 0};
  double startTime = .5;

  tracer->TracePoint(startPoint, startTime, outTrace, outTimes);

  // Leaves the grid at (1, 1) and coasts on at the same velocity to the end of the window.
  VecPt3d expectedOutTrace = {{.5, .5, 0}, {1, 1, 0}, {10, 10, 0}};
  VecDbl expectedOutTimes = {.5, 1, 10};
  TS_ASSERT_DELTA_VECPT3D(expectedOutTrace, outTrace, .0001);
  TS_ASSERT_DELTA_VEC(expectedOutTimes, outTimes, .0001);
} // XmGridTraceUnitTests::testTracePoint
//------------------------------------------------------------------------------
/// \brief Speed is limited to .25. It doesnt reach the edge because it goes below min delta time
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testMaxChangeDistance()
{
  BSHP<XmGridTrace> tracer;
  iCreateDefaultSingleCell(tracer);
  tracer->SetMaxChangeDistance(.25);

  VecPt3d outTrace;
  VecDbl outTimes;
  Pt3d startPoint = {.5, .5, 0};
  double startTime = .5;

  tracer->TracePoint(startPoint, startTime, outTrace, outTimes);

  // Leaves at (1, 1) at 1 and coasts on at (1, 1) to the end of the window at 10.
  VecPt3d expectedOutTrace = {{.5, .5, 0},
                              {0.67677668424809445, 0.67677668424809445, 0.00000000000000000},
                              {0.85355336849618890, 0.85355336849618890, 0.00000000000000000},
                              {1, 1, 0},
                              {10, 10, 0}};
  VecDbl expectedOutTimes = {.5, 0.67677668424809445, 0.85355336849618890, 1, 10};
  TS_ASSERT_DELTA_VECPT3D(expectedOutTrace, outTrace, .0001);
  TS_ASSERT_DELTA_VEC(expectedOutTimes, outTimes, .0001);
} // XmGridTraceUnitTests::testMaxChangeDistance
//------------------------------------------------------------------------------
/// \brief test with small scalars to create more points
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testSmallScalarsTracePoint()
{
  BSHP<XmGridTrace> tracer;
  iCreateDefaultSingleCell(tracer);
  // Pinned to the fixed first step these expected values were computed with; the default
  // now derives it from max change distance (see SetInitialDeltaTime).
  tracer->SetInitialDeltaTime(1.0);

  // Push on different scalars
  double time = 0;
  VecPt3d scalars = {{.1, .1, 0}, {.1, .1, 0}, {.1, .1, 0}, {.1, .1, 0}};
  DynBitset pointActivity;
  for (int i = 0; i < 4; ++i)
  {
    pointActivity.push_back(true);
  }
  tracer->AddGridScalarsAtTime(scalars, DataLocationEnum::LOC_POINTS, pointActivity,
                               DataLocationEnum::LOC_POINTS, time);

  time = 10;
  // Uses exact same scalars/pointActivity
  tracer->AddGridScalarsAtTime(scalars, DataLocationEnum::LOC_POINTS, pointActivity,
                               DataLocationEnum::LOC_POINTS, time);

  VecPt3d outTrace;
  VecDbl outTimes;
  Pt3d startPoint = {.5, .5, 0};
  double startTime = .5;
  tracer->TracePoint(startPoint, startTime, outTrace, outTimes);

  // Leaves at (1, 1) at 5.5 and coasts on at (.1, .1) to the end of the window at 10.
  VecPt3d expectedOutTrace = {{.5, .5, 0},
                              {0.60000000149011612, 0.60000000149011612, 0},
                              {0.72000000327825542, 0.72000000327825542, 0},
                              {0.86400000542402267, 0.86400000542402267, 0},
                              {1, 1, 0},
                              {1.45, 1.45, 0}};
  VecDbl expectedOutTimes = {.5, 1.5, 2.7, 4.14, 5.5, 10};

  if (expectedOutTrace.size() == outTrace.size())
  {
    for (int i = 0; i < expectedOutTrace.size(); ++i)
    {
      TS_ASSERT_DELTA(expectedOutTrace[i].x, outTrace[i].x, .001);
      TS_ASSERT_DELTA(expectedOutTrace[i].y, outTrace[i].y, .001);
      TS_ASSERT_DELTA(expectedOutTrace[i].z, outTrace[i].z, .001);
    }
  }
  else
    TS_FAIL("Expected trace size != actual trace size");
  TS_ASSERT_DELTA_VECPT3D(expectedOutTrace, outTrace, .0001);
  TS_ASSERT_DELTA_VEC(expectedOutTimes, outTimes, 0.001);
} // XmGridTraceUnitTests::testSmallScalarsTracePoint
//------------------------------------------------------------------------------
/// \brief test behavior when having large changes in direction
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testStrongDirectionChange()
{
  BSHP<XmGridTrace> tracer;
  iCreateDefaultSingleCell(tracer);

  tracer->SetMaxChangeDirectionInRadians(XM_PI * .2);
  tracer->SetMinDeltaTime(-1);
  // Push on different scalars
  double time = 0;
  VecPt3d scalars = {{0, 1, 0}, {-1, 0, 0}, {0, -1, 0}, {1, 0, 0}};
  DynBitset pointActivity;
  for (int i = 0; i < 4; ++i)
  {
    pointActivity.push_back(true);
  }
  tracer->AddGridScalarsAtTime(scalars, DataLocationEnum::LOC_POINTS, pointActivity,
                               DataLocationEnum::LOC_POINTS, time);

  time = 10;
  // Uses exact same scalars/pointActivity
  tracer->AddGridScalarsAtTime(scalars, DataLocationEnum::LOC_POINTS, pointActivity,
                               DataLocationEnum::LOC_POINTS, time);

  VecPt3d outTrace;
  VecDbl outTimes;
  Pt3d startPoint = {0, 0, 0};
  double startTime = .5;
  tracer->TracePoint(startPoint, startTime, outTrace, outTimes);

  VecPt3d expectedOutTrace = {{0, 0, 0},
                              {0.00000000000000000, 0.25000000000000000, 0.00000000000000000},
                              {0.074999999999999997, 0.47499999999999998, 0.00000000000000000},
                              {0.21900000214576720, 0.63699999570846555, 0.00000000000000000},
                              {0.30928799843788146, 0.66810399758815764, 0.00000000000000000},
                              {0.40229310507774352, 0.67396399235725402, 0.00000000000000000},
                              {0.48679361495018003, 0.65024498560905453, 0.00000000000000000},
                              {0.54780151323509219, 0.59909560095787040, 0.00000000000000000},
                              {0.55928876277122497, 0.56619817004051198, 0.00000000000000000},
                              {0.56114558691518779, 0.53247499044700608, 0.00000000000000000},
                              {0.55189971330840681, 0.50228363992173752, 0.00000000000000000},
                              {0.53269911067322617, 0.48131557500677169, 0.00000000000000000},
                              {0.52076836142536975, 0.47806150355091476, 0.00000000000000000},
                              {0.50886902895577013, 0.47838753608466128, 0.00000000000000000},
                              {0.49867742691962913, 0.48264835153512164, 0.00000000000000000},
                              {0.49224616907898289, 0.49014090685121131, 0.00000000000000000},
                              {0.49173935940609609, 0.49438094923206660, 0.00000000000000000},
                              {0.49250246625151450, 0.49839053740482164, 0.00000000000000000},
                              {0.49454361321306389, 0.50154755045413602, 0.00000000000000000},
                              {0.49745717820065949, 0.50317358562752867, 0.00000000000000000},
                              {0.49888395770889871, 0.50301615091938545, 0.00000000000000000},
                              {0.50012160117661586, 0.50244704462921241, 0.00000000000000000},
                              {0.50095740046883197, 0.50152383477622209, 0.00000000000000000},
                              {0.50107955145675120, 0.50098875888952354, 0.00000000000000000},
                              {0.50105605626599747, 0.50045352403892940, 0.00000000000000000},
                              {0.50086894918345870, 0.49998474718699493, 0.00000000000000000},
                              {0.50053945884260675, 0.49966662451478433, 0.00000000000000000},
                              {0.50034430627617277, 0.49962054739305783, 0.00000000000000000},
                              {0.50015012042108842, 0.49962997721910873, 0.00000000000000000},
                              {0.49998265395837810, 0.49970077747304897, 0.00000000000000000},
                              {0.49987374966305814, 0.49982308521808211, 0.00000000000000000},
                              {0.49986302487024292, 0.49988726006383088, 0.00000000000000000},
                              {0.49986815504448728, 0.49994012045071656, 0.00000000000000000}};
  VecDbl expectedOutTimes = {.5,
                             0.75000000000000000,
                             1.0500000000000000,
                             1.4100000000000001,
                             1.6260000000000001,
                             1.8852000000000002,
                             2.1962400000000004,
                             2.5694880000000002,
                             2.7934368000000003,
                             3.0621753600000003,
                             3.3846616320000003,
                             3.7716451584000001,
                             4.0038352742400001,
                             4.2824634132480002,
                             4.6168171800576001,
                             5.0180417002291202,
                             5.2587764123320317,
                             5.5476580668555258,
                             5.8943160522837186,
                             6.3103056347975501,
                             6.5598993843058491,
                             6.8594118837158078,
                             7.2188268830077584,
                             7.4344758825829285,
                             7.6932546820731327,
                             8.0037892414613783,
                             8.3764307127272737,
                             8.6000155954868092,
                             8.8683174547982535,
                             9.1902796859719871,
                             9.5766343633804656,
                             9.7883171816902319,
                             10.000000000000000};
  TS_ASSERT_DELTA_VECPT3D(expectedOutTrace, outTrace, .0001);
  TS_ASSERT_DELTA_VEC(expectedOutTimes, outTimes, .0001);
} // XmGridTraceUnitTests::testStrongDirectionChange
//------------------------------------------------------------------------------
/// \brief test setting max tracing time
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testMaxTracingTime()
{
  BSHP<XmGridTrace> tracer;
  iCreateDefaultSingleCell(tracer);

  tracer->SetMaxChangeDirectionInRadians(XM_PI * .2);
  tracer->SetMinDeltaTime(-1);
  tracer->SetMaxTracingTime(5);
  // Push on different scalars
  double time = 0;
  VecPt3d scalars = {{0, 1, 0}, {-1, 0, 0}, {0, -1, 0}, {1, 0, 0}};
  DynBitset pointActivity;
  for (int i = 0; i < 4; ++i)
  {
    pointActivity.push_back(true);
  }
  tracer->AddGridScalarsAtTime(scalars, DataLocationEnum::LOC_POINTS, pointActivity,
                               DataLocationEnum::LOC_POINTS, time);

  time = 10;
  // Uses exact same scalars/pointActivity
  tracer->AddGridScalarsAtTime(scalars, DataLocationEnum::LOC_POINTS, pointActivity,
                               DataLocationEnum::LOC_POINTS, time);

  VecPt3d outTrace;
  VecDbl outTimes;
  Pt3d startPoint = {0, 0, 0};
  double startTime = .5;
  tracer->TracePoint(startPoint, startTime, outTrace, outTimes);

  VecPt3d expectedOutTrace = {{0, 0, 0},
                              {0.00000000000000000, 0.25000000000000000, 0.00000000000000000},
                              {0.074999999999999997, 0.47499999999999998, 0.00000000000000000},
                              {0.21900000214576720, 0.63699999570846555, 0.00000000000000000},
                              {0.30928799843788146, 0.66810399758815764, 0.00000000000000000},
                              {0.40229310507774352, 0.67396399235725402, 0.00000000000000000},
                              {0.48679361495018003, 0.65024498560905453, 0.00000000000000000},
                              {0.54780151323509219, 0.59909560095787040, 0.00000000000000000},
                              {0.55928876277122497, 0.56619817004051198, 0.00000000000000000},
                              {0.56114558691518779, 0.53247499044700608, 0.00000000000000000},
                              {0.55189971330840681, 0.50228363992173752, 0.00000000000000000},
                              {0.53269911067322617, 0.48131557500677169, 0.00000000000000000},
                              {0.52076836142536975, 0.47806150355091476, 0.00000000000000000},
                              {0.50886902895577013, 0.47838753608466128, 0.00000000000000000},
                              {0.49867742691962913, 0.48264835153512164, 0.00000000000000000},
                              {0.49224616907898289, 0.49014090685121131, 0.00000000000000000},
                              {0.49173935940609609, 0.49438094923206660, 0.00000000000000000},
                              {0.49237657318600692, 0.49772905815126539, 0.00000000000000000}};
  VecDbl expectedOutTimes = {.5,
                             0.75000000000000000,
                             1.0500000000000000,
                             1.4100000000000001,
                             1.6260000000000001,
                             1.8852000000000002,
                             2.1962400000000004,
                             2.5694880000000002,
                             2.7934368000000003,
                             3.0621753600000003,
                             3.3846616320000003,
                             3.7716451584000001,
                             4.0038352742400001,
                             4.2824634132480002,
                             4.6168171800576001,
                             5.0180417002291202,
                             5.2587764123320317,
                             5.5};
  TS_ASSERT_DELTA_VECPT3D(expectedOutTrace, outTrace, .0001);
  TS_ASSERT_DELTA_VEC(expectedOutTimes, outTimes, .0001);
} // XmGridTraceUnitTests::testMaxTracingTime
//------------------------------------------------------------------------------
/// \brief test setting the max tracing distance
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testMaxTracingDistance()
{
  BSHP<XmGridTrace> tracer;
  iCreateDefaultSingleCell(tracer);

  tracer->SetMaxChangeDirectionInRadians(XM_PI * .2);
  tracer->SetMinDeltaTime(-1);
  tracer->SetMaxTracingDistance(1.0);
  // Push on different scalars
  double time = 0;
  VecPt3d scalars = {{0, 1, 0}, {-1, 0, 0}, {0, -1, 0}, {1, 0, 0}};
  DynBitset pointActivity;
  for (int i = 0; i < 4; ++i)
  {
    pointActivity.push_back(true);
  }
  tracer->AddGridScalarsAtTime(scalars, DataLocationEnum::LOC_POINTS, pointActivity,
                               DataLocationEnum::LOC_POINTS, time);

  time = 10;
  // Uses exact same scalars/pointActivity
  tracer->AddGridScalarsAtTime(scalars, DataLocationEnum::LOC_POINTS, pointActivity,
                               DataLocationEnum::LOC_POINTS, time);

  VecPt3d outTrace;
  VecDbl outTimes;
  Pt3d startPoint = {0, 0, 0};
  double startTime = .5;
  tracer->TracePoint(startPoint, startTime, outTrace, outTimes);

  VecPt3d expectedOutTrace = {{0, 0, 0},
                              {0.00000000000000000, 0.25000000000000000, 0.00000000000000000},
                              {0.074999999999999997, 0.47499999999999998, 0.00000000000000000},
                              {0.21900000214576720, 0.63699999570846555, 0.00000000000000000},
                              {0.30928799843788146, 0.66810399758815764, 0.00000000000000000},
                              {0.40229310507774352, 0.67396399235725402, 0.00000000000000000},
                              {0.48679361495018003, 0.65024498560905453, 0.00000000000000000},
                              {0.50183556502673621, 0.63763372523131490, 0.00000000000000000}};
  VecDbl expectedOutTimes = {.5,
                             0.75000000000000000,
                             1.0500000000000000,
                             1.4100000000000001,
                             1.6260000000000001,
                             1.8852000000000002,
                             2.1962400000000004,
                             2.4774609356360582};
  TS_ASSERT_DELTA_VECPT3D(expectedOutTrace, outTrace, .0001);
  TS_ASSERT_DELTA_VEC(expectedOutTimes, outTimes, .0001);
} // XmGridTraceUnitTests::testMaxTracingDistance
//------------------------------------------------------------------------------
/// \brief test behavior when starting point is out of the cell
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testStartOutOfCell()
{
  BSHP<XmGridTrace> tracer;
  iCreateDefaultSingleCell(tracer);

  VecPt3d outTrace;
  VecDbl outTimes;
  Pt3d startPoint = {-.1, 0, 0};
  double startTime = .5;

  tracer->TracePoint(startPoint, startTime, outTrace, outTimes);

  VecPt3d expectedOutTrace = {};
  VecDbl expectedOutTimes = {};
  TS_ASSERT_DELTA_VECPT3D(expectedOutTrace, outTrace, .0001);
  TS_ASSERT_DELTA_VEC(expectedOutTimes, outTimes, .0001);
} // XmGridTraceUnitTests::testStartOutOfCell
//------------------------------------------------------------------------------
/// \brief test the angle function
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testDotProduct()
{
  TS_ASSERT_DELTA(iGetDirAsCosTheta(0, 1, 1, 0), 0, .1);     // 90 degree angle
  TS_ASSERT_DELTA(iGetDirAsCosTheta(0, 1, 1, 1), .707, .1);  // 45 degree angle
  TS_ASSERT_DELTA(iGetDirAsCosTheta(0, 1, 0, -1), -1, .1);   // 180 degree angle
  TS_ASSERT_DELTA(iGetDirAsCosTheta(1, 1, -1, -1), -1, .1);  // 180 degree angle
  TS_ASSERT_DELTA(iGetDirAsCosTheta(2, 5, 3, 6), .9965, .1); // almost 0 degree angle
  TS_ASSERT_DELTA(iGetDirAsCosTheta(0, 1, 0, 1), 1, .1);     // 0 degree angle
} // XmGridTraceUnitTests::testDotProduct
//------------------------------------------------------------------------------
/// \brief test behavior when starting beyond the second time step
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testBeyondTimestep()
{
  BSHP<XmGridTrace> tracer;
  iCreateDefaultSingleCell(tracer);

  VecPt3d outTrace;
  VecDbl outTimes;
  Pt3d startPoint = {.5, .5, 0};
  double startTime = 10.1; // Just beyond the 2nd time

  tracer->TracePoint(startPoint, startTime, outTrace, outTimes);

  VecPt3d expectedOutTrace = {};
  VecDbl expectedOutTimes = {};
  TS_ASSERT_DELTA_VECPT3D(expectedOutTrace, outTrace, .0001);
  TS_ASSERT_DELTA_VEC(expectedOutTimes, outTimes, .0001);
  // An empty trace on its own does not say which of several unrelated things happened, which
  // is how this case went unnoticed as an extraction failure. The field simply is not known
  // this far ahead yet, so the trace is waiting -- supplying a later time step starts it.
  TS_ASSERT_EQUALS((int)GTEXIT_WAITING_FOR_TIME_STEP, (int)tracer->GetExitReason());
} // XmGridTraceUnitTests::testBeyondTimestep
//------------------------------------------------------------------------------
/// \brief test the behavior when starting before the first timestep
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testBeforeTimestep()
{
  BSHP<XmGridTrace> tracer;
  iCreateDefaultSingleCell(tracer);

  VecPt3d outTrace;
  VecDbl outTimes;
  Pt3d startPoint = {.5, .5, 0};
  double startTime = -0.1; // Just beyond the 2nd time

  tracer->TracePoint(startPoint, startTime, outTrace, outTimes);

  // Leaves at (1, 1) at .4 and coasts on at (1, 1) to the end of the window at 10.
  VecPt3d expectedOutTrace = {{.5, .5, 0}, {1, 1, 0}, {10.6, 10.6, 0}};
  VecDbl expectedOutTimes = {-.1, .4, 10};
  TS_ASSERT_DELTA_VECPT3D(expectedOutTrace, outTrace, .0001);
  TS_ASSERT_DELTA_VEC(expectedOutTimes, outTimes, .0001);
} // XmGridTraceUnitTests::testBeforeTimestep
//------------------------------------------------------------------------------
/// \brief test behavior of the vector multiplier
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testVectorMultiplier()
{
  BSHP<XmGridTrace> tracer;
  iCreateDefaultSingleCell(tracer);

  tracer->SetMaxChangeDirectionInRadians(XM_PI * .2);
  tracer->SetMinDeltaTime(-1);
  tracer->SetVectorMultiplier(0.5);
  // Push on different scalars
  double time = 0;
  VecPt3d scalars = {{0, 1, 0}, {-1, 0, 0}, {0, -1, 0}, {1, 0, 0}};
  DynBitset pointActivity;
  for (int i = 0; i < 4; ++i)
  {
    pointActivity.push_back(true);
  }
  tracer->AddGridScalarsAtTime(scalars, DataLocationEnum::LOC_POINTS, pointActivity,
                               DataLocationEnum::LOC_POINTS, time);

  time = 10;
  // Uses exact same scalars/pointActivity
  tracer->AddGridScalarsAtTime(scalars, DataLocationEnum::LOC_POINTS, pointActivity,
                               DataLocationEnum::LOC_POINTS, time);

  VecPt3d outTrace;
  VecDbl outTimes;
  Pt3d startPoint = {0, 0, 0};
  double startTime = .5;
  tracer->TracePoint(startPoint, startTime, outTrace, outTimes);

  VecPt3d expectedOutTrace = {{0, 0, 0},
                              {0.00000000000000000, 0.25000000000000000, 0.00000000000000000},
                              {0.074999999999999997, 0.47499999999999998, 0.00000000000000000},
                              {0.21900000214576720, 0.63699999570846555, 0.00000000000000000},
                              {0.30928799843788146, 0.66810399758815764, 0.00000000000000000},
                              {0.40229310507774352, 0.67396399235725402, 0.00000000000000000},
                              {0.48679361495018003, 0.65024498560905453, 0.00000000000000000},
                              {0.54780151323509219, 0.59909560095787040, 0.00000000000000000},
                              {0.55928876277122497, 0.56619817004051198, 0.00000000000000000},
                              {0.56114558691518779, 0.53247499044700608, 0.00000000000000000},
                              {0.55189971330840681, 0.50228363992173752, 0.00000000000000000},
                              {0.53269911067322617, 0.48131557500677169, 0.00000000000000000},
                              {0.52076836142536975, 0.47806150355091476, 0.00000000000000000},
                              {0.50886902895577013, 0.47838753608466128, 0.00000000000000000},
                              {0.49867742691962913, 0.48264835153512164, 0.00000000000000000},
                              {0.49224616907898289, 0.49014090685121131, 0.00000000000000000},
                              {0.49175783605462037, 0.49422637094165467, 0.00000000000000000}};
  VecDbl expectedOutTimes = {.5,
                             1.0000000000000000,
                             1.6000000000000001,
                             2.3200000000000003,
                             2.7520000000000002,
                             3.2704000000000004,
                             3.8924800000000004,
                             4.6389760000000004,
                             5.0868736000000006,
                             5.6243507200000007,
                             6.2693232640000005,
                             7.0432903168000003,
                             7.5076705484800001,
                             8.0649268264960003,
                             8.7336343601152002,
                             9.5360834004582404,
                             10.000000000000000};
  TS_ASSERT_DELTA_VECPT3D(expectedOutTrace, outTrace, .0001);
  TS_ASSERT_DELTA_VEC(expectedOutTimes, outTimes, .0001);
} // XmGridTraceUnitTests::testVectorMultiplier
//------------------------------------------------------------------------------
/// \brief test behavior of multiple cells
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testMultiCell()
{
  BSHP<XmGridTrace> tracer;
  iCreateDefaultTwoCell(tracer);
  // Pinned to the fixed first step these expected values were computed with; the default
  // now derives it from max change distance (see SetInitialDeltaTime).
  tracer->SetInitialDeltaTime(1.0);

  VecPt3d outTrace;
  VecDbl outTimes;
  Pt3d startPoint = {.5, .5, 0};
  double startTime = 0;

  tracer->TracePoint(startPoint, startTime, outTrace, outTimes);

  // Leaves at (2, .5) and coasts on at its last step's speed of .2 to the end of the window at 10.
  VecPt3d expectedOutTrace = {{.5, .5, 0},
                              {0.60000000149011612, 0.50000000000000000, 0.00000000000000000},
                              {0.73200000077486038, 0.50000000000000000, 0.00000000000000000},
                              {0.90940801054239273, 0.50000000000000000, 0.00000000000000000},
                              {1.1529537134766579, 0.50000000000000000, 0.00000000000000000},
                              {1.4957102079987525, 0.50000000000000000, 0.00000000000000000},
                              {1.9923067892670629, 0.50000000000000000, 0.00000000000000000},
                              {2, .5, 0},
                              {2.0063227894759184, .5, 0}};
  VecDbl expectedOutTimes = {0,
                             1.0000000000000000,
                             2.2000000000000002,
                             3.6400000000000001,
                             5.3680000000000003,
                             7.4416000000000002,
                             9.9299199999999992,
                             9.9683860530914945,
                             10};
  TS_ASSERT_DELTA_VECPT3D(expectedOutTrace, outTrace, .0001);
  TS_ASSERT_DELTA_VEC(expectedOutTimes, outTimes, .0001);
} // XmGridTraceUnitTests::testMultiCell
//------------------------------------------------------------------------------
/// \brief Testing what happens when the maximum change in velocity is low
////         It reaches a point of high acceleration, and then the delta time
////         decreases until it goes below the minimum delta time.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testMaxChangeVelocity()
{
  BSHP<XmGridTrace> tracer;
  iCreateDefaultTwoCell(tracer);
  // Pinned to the fixed first step these expected values were computed with; the default
  // now derives it from max change distance (see SetInitialDeltaTime).
  tracer->SetInitialDeltaTime(1.0);
  tracer->SetMaxChangeVelocity(.01);
  tracer->SetMinDeltaTime(0.001);

  VecPt3d outTrace;
  VecDbl outTimes;
  Pt3d startPoint = {.5, .5, 0};
  double startTime = 0;

  tracer->TracePoint(startPoint, startTime, outTrace, outTimes);

  // Leaves at (2, .5) and coasts on at its last step's speed of .2 to the end of the window at 10.
  VecPt3d expectedOutTrace = {{.5, .5, 0},
                              {0.60000000149011612, 0.50000000000000000, 0.00000000000000000},
                              {0.66600000113248825, 0.50000000000000000, 0.00000000000000000},
                              {0.74995200067758561, 0.50000000000000000, 0.00000000000000000},
                              {0.80394992786645891, 0.50000000000000000, 0.00000000000000000},
                              {0.87154669338464741, 0.50000000000000000, 0.00000000000000000},
                              {0.95686786960840231, 0.50000000000000000, 0.00000000000000000},
                              {1.0112451727318765, 0.50000000000000000, 0.00000000000000000},
                              {1.0789334834771158, 0.50000000000000000, 0.00000000000000000},
                              {1.1637975516948893, 0.50000000000000000, 0.00000000000000000},
                              {1.2174527417415202, 0.50000000000000000, 0.00000000000000000},
                              {1.2839153379250163, 0.50000000000000000, 0.00000000000000000},
                              {1.3667568384715398, 0.50000000000000000, 0.00000000000000000},
                              {1.4187699365302351, 0.50000000000000000, 0.00000000000000000},
                              {1.4829247317645506, 0.50000000000000000, 0.00000000000000000},
                              {1.5624845364724593, 0.50000000000000000, 0.00000000000000000},
                              {1.6587784227485147, 0.50000000000000000, 0.00000000000000000},
                              {1.7743310862797812, 0.50000000000000000, 0.00000000000000000},
                              {1.9129942825173010, 0.50000000000000000, 0.00000000000000000},
                              {2, .5, 0},
                              {2.0746527088905355, .5, 0}};
  VecDbl expectedOutTimes = {0,
                             1.0000000000000000,
                             1.6000000000000001,
                             2.3200000000000003,
                             2.7520000000000002,
                             3.2704000000000004,
                             3.8924800000000004,
                             4.2657280000000002,
                             4.7136256000000003,
                             5.2511027200000004,
                             5.5735889920000004,
                             5.9605725184000002,
                             6.4249527500800001,
                             6.7035808890880002,
                             7.0379346558976001,
                             7.4391591760691202,
                             7.9206286002749442,
                             8.4983919093219331,
                             9.1917078801783187,
                             9.6267364611093829,
                             10};
  TS_ASSERT_DELTA_VECPT3D(expectedOutTrace, outTrace, .0001);
  TS_ASSERT_DELTA_VEC(expectedOutTimes, outTimes, .0001);
} // XmGridTraceUnitTests::testMaxChangeVelocity
//------------------------------------------------------------------------------
/// \brief Test behavior for unique timesteps
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testUniqueTimeSteps()
{
  BSHP<XmGridTrace> tracer;
  iCreateDefaultTwoCell(tracer);
  // Pinned to the fixed first step these expected values were computed with; the default
  // now derives it from max change distance (see SetInitialDeltaTime).
  tracer->SetInitialDeltaTime(1.0);

  double time = 20;
  VecPt3d scalars = {{.2, 0, 0}, {.3, 0, 0}};
  DynBitset pointActivity;
  for (int i = 0; i < 2; ++i)
  {
    pointActivity.push_back(true);
  }
  tracer->AddGridScalarsAtTime(scalars, DataLocationEnum::LOC_CELLS, pointActivity,
                               DataLocationEnum::LOC_CELLS, time);

  VecPt3d outTrace;
  VecDbl outTimes;
  Pt3d startPoint = {.5, .5, 0};
  double startTime = 10;

  tracer->TracePoint(startPoint, startTime, outTrace, outTimes);

  // Leaves at (2, .5) at 18.36261 and coasts on at its last step's speed, .27442, to the end of
  // the window at 20.
  VecPt3d expectedOutTrace = {{0.5, 0.5, 0},
                              {0.60000000149011612, 0.5, 0},
                              {0.74400000184774395, 0.5, 0},
                              {0.95481600679159162, 0.5, 0},
                              {1.2691074101881981, 0.5, 0},
                              {1.747260385068264, 0.5, 0},
                              {2, 0.5, 0},
                              {2.449326304114714, 0.5, 0}};
  VecDbl expectedOutTimes = {10,
                             11,
                             12.199999999999999,
                             13.640000000000001,
                             15.368,
                             17.441600000000001,
                             18.362609001148471,
                             20};
  TS_ASSERT_DELTA_VECPT3D(expectedOutTrace, outTrace, .0001);
  TS_ASSERT_DELTA_VEC(expectedOutTimes, outTimes, .0001);
} // XmGridTraceUnitTests::testUniqueTimeSteps
//------------------------------------------------------------------------------
/// \brief 2nd cell is inactive in the 2nd time step.
/////        Thus it does not pull as hard. Also once the point reaches the 2nd cell
/////        It stops entirely.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testInactiveCell()
{
  BSHP<XmGridTrace> tracer;
  iCreateDefaultTwoCell(tracer);
  // Pinned to the fixed first step these expected values were computed with; the default
  // now derives it from max change distance (see SetInitialDeltaTime).
  tracer->SetInitialDeltaTime(1.0);

  double time = 20;
  VecPt3d scalars = {{.2, 0, 0}, {99999, 0, 0}};
  DynBitset pointActivity;
  pointActivity.push_back(true);
  pointActivity.push_back(false);
  tracer->AddGridScalarsAtTime(scalars, DataLocationEnum::LOC_CELLS, pointActivity,
                               DataLocationEnum::LOC_CELLS, time);

  VecPt3d outTrace;
  VecDbl outTimes;
  Pt3d startPoint = {.5, .5, 0};
  double startTime = 10;

  tracer->TracePoint(startPoint, startTime, outTrace, outTimes);

  VecPt3d expectedOutTrace = {{0.5, 0.5, 0},
                              {0.60000000149011612, 0.5, 0},
                              {0.74280000120401379, 0.5, 0},
                              {0.94575130454301826, 0.5, 0},
                              {1, 0.5, 0}};
  VecDbl expectedOutTimes = {10,
                             11,
                             12.199999999999999,
                             13.640000000000001,
                             13.969279307058475};
  TS_ASSERT_DELTA_VECPT3D(expectedOutTrace, outTrace, .0001);
  TS_ASSERT_DELTA_VEC(expectedOutTimes, outTimes, .0001);
  // An inactive cell is not the grid's boundary: the trace stops at its edge, not coasting on.
  TS_ASSERT_EQUALS((int)GTEXIT_LEFT_GRID, (int)tracer->GetExitReason());
} // XmGridTraceUnitTests::testInactiveCell
//------------------------------------------------------------------------------
/// \brief The point starts in an inactive cell, and doesnt move
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testStartInactiveCell()
{
  BSHP<XmGridTrace> tracer;
  iCreateDefaultTwoCell(tracer);

  double time = 20;
  VecPt3d scalars = {{1, 0, 0}, {99999, 0, 0}};
  DynBitset pointActivity;
  pointActivity.push_back(false);
  pointActivity.push_back(true);
  tracer->AddGridScalarsAtTime(scalars, DataLocationEnum::LOC_CELLS, pointActivity,
                               DataLocationEnum::LOC_CELLS, time);

  VecPt3d outTrace;
  VecDbl outTimes;
  Pt3d startPoint = {.5, .5, 0};
  double startTime = 10;

  tracer->TracePoint(startPoint, startTime, outTrace, outTimes);

  VecPt3d expectedOutTrace = {};
  VecDbl expectedOutTimes = {};
  TS_ASSERT_DELTA_VECPT3D(expectedOutTrace, outTrace, .0001);
  TS_ASSERT_DELTA_VEC(expectedOutTimes, outTimes, .0001);
} // XmGridTraceUnitTests::testStartInactiveCell
//------------------------------------------------------------------------------
/// \brief 2nd cell is inactive in the 2nd time step.
/////        Thus it does not pull as hard. Also once the point reaches the 2nd cell
/////        It stops entirely.
//------------------------------------------------------------------------------
//! [snip_test_Example_XmGridTrace]
void XmGridTraceUnitTests::testTutorial()
{
  // Graph with scalar vectors indicated
  //  ->   ->
  //  6----7----8|
  //  |    |    |v
  //  |    |    |
  //  |    |    |
  // ^|    |    |
  // |3----4----5|
  //  |    |    |v
  //  |    |    |
  //  |    |    |
  // ^|    |    |
  // |0----1----2
  //      <-   <--
  // Step 1: Create the grid
  VecPt3d points = {{0, 0, 0}, {1, 0, 0}, {2, 0, 0}, {0, 1, 0}, {1, 1, 0},
                    {2, 1, 0}, {0, 2, 0}, {1, 2, 0}, {2, 2, 0}};
  VecInt cells = {XMU_QUAD, 4, 0, 1, 4, 3, XMU_QUAD, 4, 1, 2, 5, 4,
                  XMU_QUAD, 4, 3, 4, 7, 6, XMU_QUAD, 4, 4, 5, 8, 7};
  std::shared_ptr<XmUGrid> ugrid = XmUGrid::New(points, cells);

  // Step 2: Create the tracer from the grid
  BSHP<XmGridTrace> tracer = XmGridTrace::New(ugrid);

  // Step 3: Set up the constraints on the tracer
  tracer->SetVectorMultiplier(2);
  tracer->SetMaxTracingTime(-1);
  tracer->SetMaxTracingDistance(-1);
  tracer->SetMinDeltaTime(.01);
  tracer->SetMaxChangeDistance(-1);
  tracer->SetMaxChangeVelocity(-1);
  tracer->SetMaxChangeDirectionInRadians(XM_PI / 4);

  // Step 4: Set up the velocity vectors for both time steps. Insert timesteps sequentially
  double time = 0;
  // Scalars are set such that they circle around the edge of the graph in a clockwise direction
  // Z component is not used in scalars
  VecPt3d scalars1 = {{0, 1, 0},   {-.1, 0, 0}, {-1, 0, 0}, {0, .1, 0}, {0, 0, 0},
                      {0, -.1, 0}, {1, 0, 0},   {.1, 0, 0}, {0, -1, 0}};
  DynBitset pointActivity;
  for (int i = 0; i < 9; ++i)
  {
    pointActivity.push_back(true);
  }
  tracer->AddGridScalarsAtTime(scalars1, DataLocationEnum::LOC_POINTS, pointActivity,
                               DataLocationEnum::LOC_POINTS, time);

  // For the second timestep scalars are doubled to indicate an increase in magnitude
  VecPt3d scalars2 = {{0, 2, 0},   {-.2, 0, 0}, {-2, 0, 0}, {0, .2, 0}, {0, 0, 0},
                      {0, -.2, 0}, {2, 0, 0},   {.2, 0, 0}, {0, -2, 0}};
  time = 20;
  // Uses exact same scalars/pointActivity
  tracer->AddGridScalarsAtTime(scalars2, DataLocationEnum::LOC_POINTS, pointActivity,
                               DataLocationEnum::LOC_POINTS, time);

  VecPt3d outTrace;
  VecDbl outTimes;
  Pt3d startPoint = {.5, .5, 0};
  double startTime = 0;

  // Step 5: Trace the point
  tracer->TracePoint(startPoint, startTime, outTrace, outTimes);
  // show the cause for termination by calling GetExitMessage
  // std::cout << tracer->GetExitMessage();

  // Expected values for this simulation
  VecPt3d expectedOutTrace = {{0.5, 0.5, 0},
                              {0.5, 1.5, 0},
                              {0.62600000187754634, 1.6260000018775462, 0},
                              {0.82611968728899965, 1.7455603212296962, 0},
                              {0.97840008102011689, 1.7810753047635555, 0},
                              {1.0280095840364933, 1.7824472100312621, 0},
                              {1.0861189816907613, 1.7608732599310344, 0},
                              {1.1492686295114336, 1.6802752810470523, 0},
                              {1.2097920698566107, 1.5101408581884392, 0},
                              {1.2515951471975522, 1.2181485463468757, 0},
                              {1.2515951471975522, 0.84053651390559747, 0},
                              {1.2181758214493843, 0.78780883088769804, 0},
                              {1.1632869448015855, 0.73137186792498654, 0},
                              {1.0771209832183524, 0.67899546053648097, 0},
                              {1.0129487663521615, 0.66357815692798783, 0},
                              {0.97169356095126669, 0.66199025753694563, 0},
                              {0.92552080990281416, 0.70419149113367874, 0},
                              {0.88530832700558759, 0.83950990950827409, 0},
                              {0.87513974259796246, 1.0941588844381676, 0},
                              {0.90077009637050098, 1.128146252166127, 0},
                              {0.943692705404238, 1.1613833261644337, 0},
                              {0.97709108330292604, 1.1730361561747586, 0},
                              {0.99894959169213471, 1.1759300874982919, 0},
                              {1.0124203987349505, 1.1760105163064269, 0},
                              {1.0275428271398932, 1.1645289800266216, 0},
                              {1.042848666622334, 1.1337546211004945, 0},
                              {1.055142468614698, 1.0758075939238765, 0},
                              {1.0585305184379035, 0.98540145004498747, 0},
                              {1.0556233679912082, 0.97374570199926891, 0},
                              {1.0492587242876892, 0.9602613226646981, 0},
                              {1.0375007181419984, 0.94568649411103145, 0},
                              {1.017827020259642, 0.93210280494582176, 0},
                              {1.0175992759724071, 0.93204300863222744, 0}};
  VecDbl expectedOutTimes = {0,
                             1,
                             2.2000000000000002,
                             3.6400000000000001,
                             4.5040000000000004,
                             4.7632000000000003,
                             5.0742400000000005,
                             5.4474880000000008,
                             5.8953856000000009,
                             6.432862720000001,
                             7.0778352640000008,
                             7.8518023168000006,
                             8.7805627801600004,
                             9.8950753361920007,
                             10.563782869811201,
                             10.96500738998272,
                             11.446476814188543,
                             12.024240123235531,
                             12.717556094091917,
                             13.54953525911958,
                             14.547910257152775,
                             15.146935255972693,
                             15.506350255264643,
                             15.721999254839814,
                             15.980778054330019,
                             16.291312613718265,
                             16.663954084984159,
                             17.111123850503233,
                             17.647727569126122,
                             18.291652031473589,
                             19.064361386290546,
                             19.991612612070895,
                             20};
  TS_ASSERT_DELTA_VECPT3D(expectedOutTrace, outTrace, .0001);
  TS_ASSERT_DELTA_VEC(expectedOutTimes, outTimes, .0001);
} // XmGridTraceUnitTests::testTutorial
  //! [snip_test_Example_XmGridTrace]
//------------------------------------------------------------------------------
/// \brief A trace through a field that changes between timesteps follows neither timestep.
///
/// This is the regression guard for the time interpolation, which is the whole reason this
/// tracer is worth routing a display option through: a tracer that samples one frozen
/// timestep would be no better than the render-time drifter it replaces.
///
/// The field rotates from +x at the first timestep to +y at the second rather than
/// reversing, so the interpolated velocity never passes through zero and cannot trip the
/// "velocity has gone to zero" exit partway along.
///
/// The first assertion is the one that catches an inverted interpolation: a particle
/// released exactly at the first timestep must be advected by that timestep's field alone,
/// so its first step is due east with y untouched. Weighting each timestep by its own
/// distance from the current time instead sends that first step due north.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testTimeVaryingFieldChangesPath()
{
  // One cell spanning the whole domain, so cell-located scalars give a spatially uniform
  // field and any curvature in the path can only have come from time.
  VecPt3d points = {{0, 0, 0}, {10, 0, 0}, {10, 10, 0}, {0, 10, 0}};
  VecInt cells = {XMU_QUAD, 4, 0, 1, 2, 3};
  std::shared_ptr<XmUGrid> ugrid = XmUGrid::New(points, cells);

  DynBitset activity;
  activity.push_back(true);

  auto traceWithField = [&](const Pt3d& a_first, const Pt3d& a_second, VecPt3d& a_outTrace) {
    BSHP<XmGridTrace> tracer = XmGridTrace::New(ugrid);
    tracer->SetVectorMultiplier(1);
    tracer->SetMaxTracingTime(5);
    tracer->SetMaxTracingDistance(100);
    tracer->SetMinDeltaTime(.01);
    tracer->SetMaxChangeDistance(.5);
    tracer->SetMaxChangeVelocity(-1);
    tracer->SetMaxChangeDirectionInRadians(XM_PI); // never subdivide on direction
    VecPt3d first = {a_first};
    VecPt3d second = {a_second};
    tracer->AddGridScalarsAtTime(first, DataLocationEnum::LOC_CELLS, activity,
                                 DataLocationEnum::LOC_CELLS, 0.0);
    tracer->AddGridScalarsAtTime(second, DataLocationEnum::LOC_CELLS, activity,
                                 DataLocationEnum::LOC_CELLS, 10.0);
    VecDbl outTimes;
    tracer->TracePoint({1, 1, 0}, 0.0, a_outTrace, outTimes);
    TS_ASSERT_EQUALS(a_outTrace.size(), outTimes.size());
  };

  const Pt3d startPoint = {1, 1, 0};

  VecPt3d rotating;
  traceWithField({1, 0, 0}, {0, 1, 0}, rotating);

  // The same field at both timesteps -- what a single-timestep tracer would produce.
  VecPt3d frozen;
  traceWithField({1, 0, 0}, {1, 0, 0}, frozen);

  TS_ASSERT(rotating.size() >= 3);
  TS_ASSERT(frozen.size() >= 3);

  // Released at the first timestep, so the first step is that timestep's field alone.
  TS_ASSERT_DELTA(startPoint.y, rotating[1].y, 1e-9);
  TS_ASSERT(rotating[1].x > startPoint.x);

  // A frozen field never turns.
  for (size_t i = 0; i < frozen.size(); ++i)
  {
    TS_ASSERT_DELTA(startPoint.y, frozen[i].y, 1e-9);
  }

  // A changing one does, and that difference is the feature.
  TS_ASSERT(rotating.back().y > startPoint.y + 0.1);
  TS_ASSERT(rotating.back().x < frozen.back().x);
} // XmGridTraceUnitTests::testTimeVaryingFieldChangesPath
//------------------------------------------------------------------------------
/// \brief A single-window batch returns exactly what serial TracePoint calls return.
///
/// The batch exists to cross a language boundary once instead of once per seed, so its value
/// depends on being a faithful stand-in. Comparing against serial TracePoint on an identical
/// fixture is a stronger oracle than a recorded baseline, which would drift with the tracer
/// rather than pin the equivalence.
///
/// The seeds cover the shapes a caller has to handle: traces that leave the grid, and a seed
/// outside the grid entirely, which yields no polyline at all.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testBatchMatchesSerialTracePoint()
{
  const VecPt3d seeds = {{.5, .5, 0}, {.25, .75, 0}, {-.1, 0, 0}};
  const VecDbl seedTimes = {.5, .5, .5};

  BSHP<XmGridTrace> serialTracer;
  iCreateDefaultSingleCell(serialTracer);
  std::vector<VecPt3d> serialTraces(seeds.size());
  std::vector<VecDbl> serialTimes(seeds.size());
  std::vector<XmGridTraceExitEnum> serialReasons(seeds.size());
  for (size_t i = 0; i < seeds.size(); ++i)
  {
    serialTracer->TracePoint(seeds[i], seedTimes[i], serialTraces[i], serialTimes[i]);
    serialReasons[i] = serialTracer->GetExitReason();
  }

  BSHP<XmGridTrace> batchTracer;
  iCreateDefaultSingleCell(batchTracer);
  batchTracer->StartTraces(seeds, seedTimes);
  batchTracer->ContinueTraces();
  std::vector<VecPt3d> batchTraces;
  std::vector<VecDbl> batchTimes;
  std::vector<XmGridTraceExitEnum> reasons;
  batchTracer->GetTraceResults(batchTraces, batchTimes, reasons);

  TS_ASSERT_EQUALS(seeds.size(), batchTraces.size());
  TS_ASSERT_EQUALS(seeds.size(), batchTimes.size());
  TS_ASSERT_EQUALS(seeds.size(), reasons.size());
  for (size_t i = 0; i < seeds.size(); ++i)
  {
    TS_ASSERT_DELTA_VECPT3D(serialTraces[i], batchTraces[i], 1e-12);
    TS_ASSERT_DELTA_VEC(serialTimes[i], batchTimes[i], 1e-12);
    // GetExitReason is the single-point path's answer to what GetTraceResults reports per
    // seed; if they can disagree, a caller cannot use TracePoint and the batch interchangeably.
    TS_ASSERT_EQUALS((int)reasons[i], (int)serialReasons[i]);
    // Positions and times are documented as parallel arrays, so a caller may zip them.
    TS_ASSERT_EQUALS(batchTraces[i].size(), batchTimes[i].size());
  }

  // The seed outside the grid produces no polyline -- callers cannot assume one per seed.
  TS_ASSERT(batchTraces[2].empty());
  TS_ASSERT_EQUALS((int)GTEXIT_SEED_NOT_TRACEABLE, (int)reasons[2]);
  TS_ASSERT(batchTraces[0].size() >= 2);
  TS_ASSERT(batchTraces[1].size() >= 2);

  // A caller supplying the wrong number of start times has a bug; seeding the common prefix
  // would hide it, so the whole batch is refused.
  batchTracer->StartTraces(seeds, {.5});
  batchTracer->GetTraceResults(batchTraces, batchTimes, reasons);
  TS_ASSERT(batchTraces.empty());
  TS_ASSERT(batchTimes.empty());
  TS_ASSERT(reasons.empty());
} // XmGridTraceUnitTests::testBatchMatchesSerialTracePoint
//------------------------------------------------------------------------------
/// \brief The seed speeds describe the field, not the tracing.
///
/// A caller sizing a glyph by speed reads this instead of interpolating the field a second
/// time, so it has to be the field's own value: unscaled by the vector multiplier, and
/// XM_NODATA -- not zero, which is a legal speed -- for a seed the tracer never evaluated.
/// The default fixture's field is a uniform (1, 1),
/// which makes the expected speed exactly sqrt(2) everywhere the grid covers.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testSeedMagnitudesReportTheField()
{
  // The third seed is off the grid, so it is never evaluated.
  const VecPt3d seeds = {{.5, .5, 0}, {.25, .75, 0}, {-.1, 0, 0}};
  const VecDbl seedTimes = {.5, .5, .5};
  const double expected = sqrt(2.0);

  BSHP<XmGridTrace> tracer;
  iCreateDefaultSingleCell(tracer);
  tracer->StartTraces(seeds, seedTimes);
  tracer->ContinueTraces();

  VecDbl magnitudes;
  tracer->GetSeedMagnitudes(magnitudes);

  // Parallel to the seeds, like everything GetTraceResults returns -- a caller matching a
  // glyph to a seed by index needs all four arrays to agree on length.
  TS_ASSERT_EQUALS(seeds.size(), magnitudes.size());
  TS_ASSERT_DELTA(expected, magnitudes[0], 1e-12);
  TS_ASSERT_DELTA(expected, magnitudes[1], 1e-12);

  // XM_NODATA rather than zero: zero is a legal speed, so a seed that never got a field
  // value has to be distinguishable from one sitting in still water. Only the exit reason
  // says which of the unevaluated cases this was.
  std::vector<VecPt3d> traces;
  std::vector<VecDbl> times;
  std::vector<XmGridTraceExitEnum> reasons;
  tracer->GetTraceResults(traces, times, reasons);
  TS_ASSERT_DELTA(XM_NODATA, magnitudes[2], 1e-12);
  TS_ASSERT_EQUALS((int)GTEXIT_SEED_NOT_TRACEABLE, (int)reasons[2]);

  // The multiplier scales how far the tracer steps, not what the field measures. If it
  // leaked in here, a caller would size its glyphs by a tracing parameter.
  BSHP<XmGridTrace> scaled;
  iCreateDefaultSingleCell(scaled);
  scaled->SetVectorMultiplier(5.0);
  scaled->StartTraces(seeds, seedTimes);
  scaled->ContinueTraces();

  VecDbl scaledMagnitudes;
  scaled->GetSeedMagnitudes(scaledMagnitudes);
  TS_ASSERT_DELTA(expected, scaledMagnitudes[0], 1e-12);
  TS_ASSERT_DELTA(expected, scaledMagnitudes[1], 1e-12);

  // A batch that was refused reports no magnitudes either, rather than a stale set from the
  // batch before it.
  tracer->StartTraces(seeds, {.5});
  tracer->GetSeedMagnitudes(magnitudes);
  TS_ASSERT(magnitudes.empty());
} // XmGridTraceUnitTests::testSeedMagnitudesReportTheField
//------------------------------------------------------------------------------
/// \brief A trace continues past the second time step once a later one is supplied.
///
/// This is the point of the whole batch design: the field is only known between the two
/// loaded time steps, so a trace that wants to run further has to stop, ask for more, and
/// resume where it was -- carrying its budgets, its adaptive step size and its previous
/// velocity with it.
///
/// The strongest assertion here is not that the continued trace is longer. It is that the
/// trace which never received the third time step is a byte-for-byte *prefix* of the one
/// that did. That is what shows resuming extends the path rather than recomputing it, and it
/// is what would fail if any carried-over state were dropped at the window boundary.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testTracesContinueAcrossTimeSteps()
{
  // One cell spanning the domain, so the field is spatially uniform and every change in the
  // path comes from time. It rotates +x -> +y -> -x across three time steps.
  VecPt3d points = {{0, 0, 0}, {40, 0, 0}, {40, 40, 0}, {0, 40, 0}};
  VecInt cells = {XMU_QUAD, 4, 0, 1, 2, 3};
  std::shared_ptr<XmUGrid> ugrid = XmUGrid::New(points, cells);

  DynBitset activity;
  activity.push_back(true);
  const VecPt3d seeds = {{20, 10, 0}};
  const VecDbl seedTimes = {0};

  auto buildTracer = [&]() {
    BSHP<XmGridTrace> tracer = XmGridTrace::New(ugrid);
    tracer->SetVectorMultiplier(1);
    tracer->SetMaxTracingTime(18);
    tracer->SetMaxTracingDistance(1000);
    tracer->SetMinDeltaTime(.01);
    tracer->SetMaxChangeDistance(.5);
    tracer->SetMaxChangeVelocity(-1);
    tracer->SetMaxChangeDirectionInRadians(XM_PI); // never subdivide on direction
    VecPt3d east = {{1, 0, 0}}, north = {{0, 1, 0}};
    tracer->AddGridScalarsAtTime(east, DataLocationEnum::LOC_CELLS, activity,
                                 DataLocationEnum::LOC_CELLS, 0.0);
    tracer->AddGridScalarsAtTime(north, DataLocationEnum::LOC_CELLS, activity,
                                 DataLocationEnum::LOC_CELLS, 10.0);
    return tracer;
  };

  // Never given the third time step: it must stop at the second and say so.
  BSHP<XmGridTrace> stopped = buildTracer();
  stopped->StartTraces(seeds, seedTimes);
  TS_ASSERT_EQUALS(1, stopped->ContinueTraces());
  std::vector<VecPt3d> stoppedTraces;
  std::vector<VecDbl> stoppedTimes;
  std::vector<XmGridTraceExitEnum> stoppedReasons;
  stopped->GetTraceResults(stoppedTraces, stoppedTimes, stoppedReasons);
  TS_ASSERT_EQUALS((int)GTEXIT_WAITING_FOR_TIME_STEP, (int)stoppedReasons[0]);
  TS_ASSERT_DELTA(10.0, stoppedTimes[0].back(), 1e-9);

  // Given the third: it must resume and run out its tracing time instead.
  BSHP<XmGridTrace> continued = buildTracer();
  continued->StartTraces(seeds, seedTimes);
  TS_ASSERT_EQUALS(1, continued->ContinueTraces());
  VecPt3d west = {{-1, 0, 0}};
  continued->AddGridScalarsAtTime(west, DataLocationEnum::LOC_CELLS, activity,
                                  DataLocationEnum::LOC_CELLS, 20.0);
  TS_ASSERT_EQUALS(0, continued->ContinueTraces());
  std::vector<VecPt3d> traces;
  std::vector<VecDbl> times;
  std::vector<XmGridTraceExitEnum> reasons;
  continued->GetTraceResults(traces, times, reasons);
  TS_ASSERT_EQUALS((int)GTEXIT_MAX_TRACING_TIME, (int)reasons[0]);
  TS_ASSERT_DELTA(18.0, times[0].back(), 1e-9);

  // Resuming extends; it does not restart.
  TS_ASSERT(traces[0].size() > stoppedTraces[0].size());
  for (size_t i = 0; i < stoppedTraces[0].size(); ++i)
  {
    TS_ASSERT_DELTA(stoppedTraces[0][i].x, traces[0][i].x, 1e-12);
    TS_ASSERT_DELTA(stoppedTraces[0][i].y, traces[0][i].y, 1e-12);
    TS_ASSERT_DELTA(stoppedTimes[0][i], times[0][i], 1e-12);
  }

  // The third time step reverses the eastward drift, so the path must turn back on itself --
  // something no single pair of these time steps can produce.
  double maxX = traces[0][0].x;
  for (const auto& pt : traces[0])
    maxX = std::max(maxX, pt.x);
  TS_ASSERT(maxX > seeds[0].x);
  TS_ASSERT(traces[0].back().x < maxX);
} // XmGridTraceUnitTests::testTracesContinueAcrossTimeSteps
//------------------------------------------------------------------------------
/// \brief Returns a tracer whose spatially uniform field rotates +x -> +y across two steps.
///
/// One cell spanning the domain, so the field is uniform in space and every change in a path
/// comes from time. Steps at t = 0 (east) and t = 10 (north) are loaded; supply a third to
/// let a trace resume past t = 10.
/// \param[out] a_activity Single-cell activity, for supplying further time steps
/// \return the tracer
//------------------------------------------------------------------------------
BSHP<XmGridTrace> iCreateRotatingFieldTracer(DynBitset& a_activity)
{
  VecPt3d points = {{0, 0, 0}, {40, 0, 0}, {40, 40, 0}, {0, 40, 0}};
  VecInt cells = {XMU_QUAD, 4, 0, 1, 2, 3};
  std::shared_ptr<XmUGrid> ugrid = XmUGrid::New(points, cells);

  a_activity.clear();
  a_activity.push_back(true);

  BSHP<XmGridTrace> tracer = XmGridTrace::New(ugrid);
  tracer->SetVectorMultiplier(1);
  tracer->SetMaxTracingTime(18);
  tracer->SetMaxTracingDistance(1000);
  tracer->SetMinDeltaTime(.01);
  tracer->SetMaxChangeDistance(.5);
  tracer->SetMaxChangeVelocity(-1);
  tracer->SetMaxChangeDirectionInRadians(XM_PI); // never subdivide on direction
  VecPt3d east = {{1, 0, 0}}, north = {{0, 1, 0}};
  tracer->AddGridScalarsAtTime(east, DataLocationEnum::LOC_CELLS, a_activity,
                               DataLocationEnum::LOC_CELLS, 0.0);
  tracer->AddGridScalarsAtTime(north, DataLocationEnum::LOC_CELLS, a_activity,
                               DataLocationEnum::LOC_CELLS, 10.0);
  return tracer;
} // iCreateRotatingFieldTracer
//------------------------------------------------------------------------------
/// \brief A redundant ContinueTraces must not change what the trace does afterwards.
///
/// XmGridTrace.h sanctions calling ContinueTraces twice with no time step in between, saying
/// it does no useful work. It used to do considerably worse than nothing: the first call ends
/// a window by clamping deltaT to exactly m_time2 - elapsed - ptTime, which for a trace
/// already sitting on m_time2 is exactly zero, and that zero was carried into the resumed
/// trace. A zero-length step moves nothing and changes no velocity, so no clamp and no
/// subdivision test could ever end the loop -- it spun forever, appending nothing, with the
/// GIL released so Python could not interrupt it.
///
/// The assertion is equality with the run that did not make the redundant call. "Does no
/// useful work" is only true if the outcome is indistinguishable.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testRedundantContinueDoesNotStallTrace()
{
  const VecPt3d seeds = {{20, 10, 0}};
  const VecDbl seedTimes = {0};
  VecPt3d west = {{-1, 0, 0}};

  DynBitset plainActivity;
  BSHP<XmGridTrace> plain = iCreateRotatingFieldTracer(plainActivity);
  plain->StartTraces(seeds, seedTimes);
  TS_ASSERT_EQUALS(1, plain->ContinueTraces());
  plain->AddGridScalarsAtTime(west, DataLocationEnum::LOC_CELLS, plainActivity,
                              DataLocationEnum::LOC_CELLS, 20.0);
  TS_ASSERT_EQUALS(0, plain->ContinueTraces());
  std::vector<VecPt3d> plainTraces;
  std::vector<VecDbl> plainTimes;
  std::vector<XmGridTraceExitEnum> plainReasons;
  plain->GetTraceResults(plainTraces, plainTimes, plainReasons);

  DynBitset activity;
  BSHP<XmGridTrace> tracer = iCreateRotatingFieldTracer(activity);
  tracer->StartTraces(seeds, seedTimes);
  TS_ASSERT_EQUALS(1, tracer->ContinueTraces());
  // The redundant call. Still waiting, because no new data arrived.
  TS_ASSERT_EQUALS(1, tracer->ContinueTraces());
  tracer->AddGridScalarsAtTime(west, DataLocationEnum::LOC_CELLS, activity,
                               DataLocationEnum::LOC_CELLS, 20.0);
  // Before the fix this call never returned.
  TS_ASSERT_EQUALS(0, tracer->ContinueTraces());
  std::vector<VecPt3d> traces;
  std::vector<VecDbl> times;
  std::vector<XmGridTraceExitEnum> reasons;
  tracer->GetTraceResults(traces, times, reasons);

  TS_ASSERT_EQUALS((int)plainReasons[0], (int)reasons[0]);
  TS_ASSERT_EQUALS(plainTraces[0].size(), traces[0].size());
  TS_ASSERT_DELTA_VECPT3D(plainTraces[0], traces[0], 1e-12);
  TS_ASSERT_DELTA_VEC(plainTimes[0], times[0], 1e-12);
} // XmGridTraceUnitTests::testRedundantContinueDoesNotStallTrace
//------------------------------------------------------------------------------
/// \brief A seed released after the loaded window waits for its data instead of failing.
///
/// StartTraces takes a release time per seed so a batch can be staggered, which makes a seed
/// timed past the current window an ordinary input. It used to be reported as
/// GTEXIT_EXTRACTION_FAILED, which iIsTerminal treats as terminal, so the seed was dead: the
/// time step covering it could arrive and ContinueTraces would never look at it again. The
/// mid-trace clamp had always called this same condition WAITING; only the seed path did not.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testSeedReleasedAfterWindowWaitsThenTraces()
{
  DynBitset activity;
  BSHP<XmGridTrace> tracer = iCreateRotatingFieldTracer(activity);

  // Steps at t = 0 and t = 10 are loaded; this seed is released at 15.
  const VecPt3d seeds = {{20, 10, 0}};
  tracer->StartTraces(seeds, {15});
  TS_ASSERT_EQUALS(1, tracer->ContinueTraces()); // waiting, not failed

  std::vector<VecPt3d> traces;
  std::vector<VecDbl> times;
  std::vector<XmGridTraceExitEnum> reasons;
  tracer->GetTraceResults(traces, times, reasons);
  TS_ASSERT_EQUALS((int)GTEXIT_WAITING_FOR_TIME_STEP, (int)reasons[0]);
  TS_ASSERT(traces[0].empty());

  // Now supply a window that covers t = 15. The seed must start.
  VecPt3d west = {{-1, 0, 0}};
  tracer->AddGridScalarsAtTime(west, DataLocationEnum::LOC_CELLS, activity,
                               DataLocationEnum::LOC_CELLS, 20.0);
  tracer->ContinueTraces();
  tracer->GetTraceResults(traces, times, reasons);

  TS_ASSERT(reasons[0] != GTEXIT_EXTRACTION_FAILED);
  TS_ASSERT(traces[0].size() >= 2);
  TS_ASSERT_DELTA(15.0, times[0].front(), 1e-9); // started at its own release time
  TS_ASSERT_DELTA(20.0, traces[0].front().x, 1e-9);
  TS_ASSERT_DELTA(10.0, traces[0].front().y, 1e-9);
} // XmGridTraceUnitTests::testSeedReleasedAfterWindowWaitsThenTraces
//------------------------------------------------------------------------------
/// \brief Two squares side by side, ten units across.
/// \return The grid: points 0 to 2 are the south side's, from west to east, and 3 to 5 the north's
//------------------------------------------------------------------------------
std::shared_ptr<XmUGrid> iTwoSquares()
{
  const VecPt3d points = {{0, 0, 0}, {10, 0, 0}, {20, 0, 0}, {0, 10, 0}, {10, 10, 0}, {20, 10, 0}};
  return XmUGrid::New(points, {XMU_QUAD, 4, 0, 1, 4, 3, XMU_QUAD, 4, 1, 2, 5, 4});
} // iTwoSquares
//------------------------------------------------------------------------------
/// \brief Two time steps at different data locations must not share a lookup.
///
/// The triangles a position is looked up in depend on the data location -- LOC_CELLS cuts a
/// cell around its centroid, LOC_POINTS between its own points -- so the corners found for one
/// step are not the ones to interpolate the other's vectors between. Each step has to give what
/// its own triangles do, whichever of the two comes first.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testDataLocationChangeIsNotShared()
{
  struct Step
  {
    DataLocationEnum m_loc;
    VecPt3d m_vectors;
    Pt3d m_expected; // at pt
  };
  std::shared_ptr<XmUGrid> ugrid = iTwoSquares();
  const Pt3d pt(5, 2.5, 0);
  // The vector at each point is its location, so that it is pt at pt however the square is cut.
  const Step onPoints = {DataLocationEnum::LOC_POINTS, ugrid->GetLocations(), pt};
  // The triangle there is points 0 and 1, which count for a quarter each, and the centroid. The
  // first cell's vector is the one at point 0 and the centroid, and point 1 has the cells' mean.
  const Step onCells = {DataLocationEnum::LOC_CELLS, {{8, 0, 0}, {0, 8, 0}}, Pt3d(7, 1, 0)};

  for (const bool pointsFirst : {true, false})
  {
    const Step& first = pointsFirst ? onPoints : onCells;
    const Step& second = pointsFirst ? onCells : onPoints;
    // The activity is the same in both, so the data location is all that differs.
    BSHP<XmGridTrace> tracer = XmGridTrace::New(ugrid);
    tracer->AddGridScalarsAtTime(first.m_vectors, first.m_loc, DynBitset(),
                                 DataLocationEnum::LOC_CELLS, 0);
    tracer->AddGridScalarsAtTime(second.m_vectors, second.m_loc, DynBitset(),
                                 DataLocationEnum::LOC_CELLS, 10);
    for (const bool atFirst : {true, false})
    {
      const std::string which =
        std::string(pointsFirst ? "points then cells" : "cells then points") +
        (atFirst ? ", first step" : ", second step");
      const Pt3d expected = atFirst ? first.m_expected : second.m_expected;
      VecPt3d at, field;
      tracer->SampleVectors({pt}, atFirst ? 0 : 10, at, field);
      TSM_ASSERT_EQUALS(which, size_t(1), field.size());
      if (field.size() != 1)
        continue;
      TSM_ASSERT_DELTA(which, expected.x, field[0].x, 1e-6);
      TSM_ASSERT_DELTA(which, expected.y, field[0].y, 1e-6);
    }
  }
} // XmGridTraceUnitTests::testDataLocationChangeIsNotShared
//------------------------------------------------------------------------------
/// \brief Two time steps with their activity at different locations must not share a lookup, even
///        if it is the same activity.
///
/// The first step's is of no stated location, so it is ignored and the field reaches over both
/// cells. The second's is on cells, and turns off the one to the east. A lookup there that went by
/// the first step's cells alone would find a vector for the second step too.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testActivityLocationChangeIsNotShared()
{
  BSHP<XmGridTrace> tracer = XmGridTrace::New(iTwoSquares());
  const VecPt3d east(6, Pt3d(1, 0, 0));
  DynBitset activity(2);
  activity[0] = true;
  tracer->AddGridScalarsAtTime(east, DataLocationEnum::LOC_POINTS, activity,
                               DataLocationEnum::LOC_UNKNOWN, 0);
  tracer->AddGridScalarsAtTime(east, DataLocationEnum::LOC_POINTS, activity,
                               DataLocationEnum::LOC_CELLS, 10);
  const Pt3d inWest(5, 2.5, 0), inEast(15, 2.5, 0);
  VecPt3d at, field;
  tracer->SampleVectors({inWest, inEast}, 0, at, field);
  TS_ASSERT_EQUALS(VecPt3d({inWest}), at);
} // XmGridTraceUnitTests::testActivityLocationChangeIsNotShared
//------------------------------------------------------------------------------
/// \brief Verifies a step that leaves the grid is cut against only the cells near it.
///
/// The extractor that cuts it triangulates and indexes every cell it is given, which on a grid
/// of 8 million cells took 11.6 s when that was all of them. Giving it fewer changes no
/// output, so the count of them is what has to be asserted; the paths are here to show the
/// steps did leave, and where.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testLeavingStepUsesOnlyNearbyCells()
{
  const int cellsPerSide = 50;
  BenchmarkGrid grid = iBuildBenchmarkGrid(cellsPerSide, cellsPerSide);
  BSHP<XmGridTrace> tracer = XmGridTrace::New(grid.m_ugrid);
  const VecPt3d northeast(grid.m_points.size(), Pt3d(1, 1, 0));
  for (double time : {0.0, 100.0})
  {
    tracer->AddGridScalarsAtTime(northeast, DataLocationEnum::LOC_POINTS, DynBitset(),
                                 DataLocationEnum::LOC_POINTS, time);
  }

  // A short step off the northeast corner, from the middle of the last cell.
  g_leavingSteps = g_leavingStepCells = g_cellIndexBuilds = 0;
  VecPt3d trace;
  VecDbl times;
  tracer->SetInitialDeltaTime(1);
  tracer->SetMaxTracingTime(1);
  tracer->TracePoint({49.5, 49.5, 0}, 0, trace, times);
  const VecPt3d shortStep = {{49.5, 49.5, 0}, {50, 50, 0}, {50.5, 50.5, 0}};
  TS_ASSERT_DELTA_VECPT3D(shortStep, trace, 1e-9);
  TS_ASSERT_EQUALS(size_t(1), g_leavingSteps);
  // The cell it is in, and the grid's extreme cells.
  const size_t extremeCells = 5;
  TS_ASSERT(g_leavingStepCells >= 1);
  TS_ASSERT(g_leavingStepCells <= 1 + extremeCells);

  // One the length of the grid. The box around it holds all 2500 cells; it touches those on
  // the diagonal, and the two beside each corner between them.
  g_leavingSteps = g_leavingStepCells = 0;
  tracer->SetInitialDeltaTime(60);
  tracer->SetMaxTracingTime(60);
  tracer->TracePoint({.5, .5, 0}, 0, trace, times);
  const VecPt3d longStep = {{.5, .5, 0}, {50, 50, 0}, {60.5, 60.5, 0}};
  TS_ASSERT_DELTA_VECPT3D(longStep, trace, 1e-9);
  TS_ASSERT_EQUALS(size_t(1), g_leavingSteps);
  const size_t diagonalCells = cellsPerSide + 2 * (cellsPerSide - 1);
  TS_ASSERT(g_leavingStepCells >= diagonalCells);
  TS_ASSERT(g_leavingStepCells <= diagonalCells + extremeCells);

  // The second step used the index that the first one built.
  TS_ASSERT_EQUALS(size_t(1), g_cellIndexBuilds);
} // XmGridTraceUnitTests::testLeavingStepUsesOnlyNearbyCells
//------------------------------------------------------------------------------
/// \brief Verifies a point that no cell uses, far from them all, counts for a leaving step as it
///        does in the whole grid.
///
/// Whether a place just outside of the cells passes for inside goes by a tolerance that
/// GmTriSearch takes from every point it is given. Here that place is a notch in the grid's
/// south side, which only the far point's tolerance is wide enough to carry a step across.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testLeavingStepCountsPointsOutsideTheCells()
{
  const int side = 10;
  const double notchDepth = 1e-6;
  const VecPt3d farPoints = {{-1e4, 0, 0}, {1e4, 0, 0}, {0, -1e4, 0}, {0, 1e4, 0}};
  for (size_t i = 0; i <= farPoints.size(); ++i)
  {
    BenchmarkGrid grid = iBuildBenchmarkGrid(side, side);
    VecPt3d points = grid.m_points;
    points[4].y = points[5].y = points[6].y = notchDepth;
    const bool hasFarPoint = i < farPoints.size();
    if (hasFarPoint)
      points.push_back(farPoints[i]);

    BSHP<XmGridTrace> tracer =
      XmGridTrace::New(XmUGrid::New(points, grid.m_ugrid->GetCellstream()));
    tracer->SetInitialDeltaTime(20);
    tracer->SetMaxTracingTime(20);
    const VecPt3d east(points.size(), Pt3d(1, 0, 0));
    for (double time : {0.0, 100.0})
    {
      tracer->AddGridScalarsAtTime(east, DataLocationEnum::LOC_POINTS, DynBitset(),
                                   DataLocationEnum::LOC_POINTS, time);
    }
    VecPt3d trace;
    VecDbl times;
    tracer->TracePoint({.5, notchDepth / 2, 0}, 0, trace, times);
    const std::string which = "far point " + std::to_string(i);
    TSM_ASSERT_EQUALS(which, size_t(3), trace.size());
    if (trace.size() == 3)
    {
      // Halfway up the side of the notch, or all the way across.
      TSM_ASSERT_DELTA(which, hasFarPoint ? side : 3.5, trace[1].x, 1e-6);
    }
  }
} // XmGridTraceUnitTests::testLeavingStepCountsPointsOutsideTheCells
//------------------------------------------------------------------------------
/// \brief Verifies a step that leaves past cells that cannot be cut into triangles logs nothing
///        when an earlier one has, and that what is logged of them goes by their own numbers.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testLaterLeavingStepsRepeatNoComplaints()
{
  // Three cells in a row, of which a step east from the fourth is cut against only the first, the
  // farthest west. The fourth has four points in line on its east side, and is cut until only
  // those are left. The last is just those four, with no area.
  const VecPt3d points = {{-3, 0, 0}, {-2, 0, 0}, {-1, 0, 0}, {0, 0, 0},  {3, 0, 0},  {3, 1, 0},
                          {3, 2, 0},  {3, 3, 0},  {0, 3, 0},  {-1, 3, 0}, {-2, 3, 0}, {-3, 3, 0}};
  const VecInt cells = {XMU_QUAD,    4, 0, 1, 10, 11,       //
                        XMU_QUAD,    4, 1, 2, 9,  10,       //
                        XMU_QUAD,    4, 2, 3, 8,  9,        //
                        XMU_POLYGON, 6, 3, 4, 5,  6,  7, 8, //
                        XMU_QUAD,    4, 4, 5, 6,  7};
  BSHP<XmGridTrace> tracer = XmGridTrace::New(XmUGrid::New(points, cells));
  tracer->SetInitialDeltaTime(5);
  tracer->SetMaxTracingTime(5);
  const VecPt3d east(points.size(), Pt3d(1, 0, 0));
  for (double time : {0.0, 100.0})
  {
    tracer->AddGridScalarsAtTime(east, DataLocationEnum::LOC_POINTS, DynBitset(),
                                 DataLocationEnum::LOC_POINTS, time);
  }

  g_leavingSteps = 0;
  VecPt3d trace;
  VecDbl times;
  XmLog::Instance().GetAndClearStack();
  tracer->TracePoint({1.5, 1.5, 0}, 0, trace, times);
  TS_ASSERT_EQUALS(size_t(1), g_leavingSteps);
  TS_ASSERT_DELTA_VECPT3D(VecPt3d({{1.5, 1.5, 0}, {3, 1.5, 0}, {6.5, 1.5, 0}}), trace, 1e-9);
  const MessageStack first = XmLog::Instance().GetAndClearStack();
  TS_ASSERT(!first.empty());
  for (const auto& message : first)
  {
    TSM_ASSERT(message.second, message.second == "Unable to split cell number 4 into triangles." ||
                                 message.second == "Unable to split cell number 5 into triangles.");
  }

  tracer->TracePoint({1.5, 1.25, 0}, 0, trace, times);
  TS_ASSERT_EQUALS(size_t(2), g_leavingSteps);
  TS_ASSERT_EQUALS("", XmLog::Instance().GetAndClearStackStr());
} // XmGridTraceUnitTests::testLaterLeavingStepsRepeatNoComplaints
//------------------------------------------------------------------------------
/// \brief Verifies a step that leaves past a cell where the field was looked up is cut against the
///        triangles made for that, and the cell is not cut into them again.
///
/// It would change no path, but the cell has points in line on its east side, which is logged each
/// time that it is cut.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testLeavingStepUsesTheTrianglesOfTheLookup()
{
  // The cell in question is second. The others reach farther each way, so that it is not one of the
  // extreme cells, which every leaving step is cut against.
  const VecPt3d points = {{-1, 0, 0}, {0, 0, 0},  {3, 0, 0}, {3, 1, 0},  {3, 2, 0},   {3, 3, 0},
                          {0, 3, 0},  {-1, 3, 0}, {9, 9, 0}, {10, 9, 0}, {10, 10, 0}, {9, 10, 0}};
  const VecInt cells = {XMU_QUAD,    4, 0, 1, 6,  7,       //
                        XMU_POLYGON, 6, 1, 2, 3,  4, 5, 6, //
                        XMU_QUAD,    4, 8, 9, 10, 11};
  BSHP<XmGridTrace> tracer = XmGridTrace::New(XmUGrid::New(points, cells));
  tracer->SetInitialDeltaTime(5);
  tracer->SetMaxTracingTime(5);
  const VecPt3d east(points.size(), Pt3d(1, 0, 0));
  for (double time : {0.0, 100.0})
  {
    tracer->AddGridScalarsAtTime(east, DataLocationEnum::LOC_POINTS, DynBitset(),
                                 DataLocationEnum::LOC_POINTS, time);
  }

  // The first step to leave finds the extreme cells, which takes measuring this one's triangles.
  g_leavingSteps = 0;
  VecPt3d trace;
  VecDbl times;
  tracer->TracePoint({9.5, 9.5, 0}, 0, trace, times);
  TS_ASSERT_EQUALS(size_t(1), g_leavingSteps);

  XmLog::Instance().GetAndClearStack();
  tracer->TracePoint({1.5, 1.5, 0}, 0, trace, times);
  TS_ASSERT_EQUALS(size_t(2), g_leavingSteps);
  TS_ASSERT_DELTA_VECPT3D(VecPt3d({{1.5, 1.5, 0}, {3, 1.5, 0}, {6.5, 1.5, 0}}), trace, 1e-9);
  const MessageStack messages = XmLog::Instance().GetAndClearStack();
  TS_ASSERT_EQUALS(size_t(1), messages.size());
  if (!messages.empty())
    TS_ASSERT_EQUALS("Unable to split cell number 2 into triangles.", messages.front().second);
} // XmGridTraceUnitTests::testLeavingStepUsesTheTrianglesOfTheLookup
//------------------------------------------------------------------------------
/// \brief Verifies the cells near a step cut it where the whole grid would.
///
/// The whole grid's extractor is what every step used to be cut with, and stands here as the
/// reference. The steps start inside cells, on their edges and at their corners, run along
/// edges and from corner to corner, and are short and long, over a distorted grid of quads and
/// triangles with holes in it, far from the origin as a projected one is.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testNearbyCellsCutAStepWhereTheWholeGridDoes()
{
  std::mt19937 random(7);
  std::uniform_real_distribution<double> unit(0, 1);
  // The narrowest triangle, which sizes a tolerance, is one that a wide cell off to the side is
  // cut into: a dart, whose inner corner leaves only one way to cut it.
  std::shared_ptr<XmUGrid> distorted = iDistortedGrid(30, random);
  VecPt3d gridPoints = distorted->GetLocations();
  VecInt gridCells = distorted->GetCellstream();
  const int dart = static_cast<int>(gridPoints.size());
  for (const Pt3d& pt : {Pt3d(5.01, 0, 0), Pt3d(5, 10, 0), Pt3d(0, 0, 0), Pt3d(5.002, 3, 0),
                         Pt3d(20, 20, 0), Pt3d(21, 20, 0), Pt3d(21, 21, 0), Pt3d(20, 21, 0)})
    gridPoints.push_back(pt + Pt3d(500040, 4000010, 0));
  gridCells.insert(gridCells.end(), {XMU_QUAD, 4, dart, dart + 1, dart + 2, dart + 3, //
                                     XMU_QUAD, 4, dart + 4, dart + 5, dart + 6, dart + 7});
  std::shared_ptr<XmUGrid> ugrid = XmUGrid::New(gridPoints, gridCells);
  const VecPt3d& points = ugrid->GetLocations();
  BSHP<XmUGrid2dPolylineDataExtractor> whole =
    XmUGrid2dPolylineDataExtractor::New(ugrid, DataLocationEnum::LOC_POINTS);
  const auto index = std::make_shared<const XmCellIndex2d>(ugrid);
  XmTriangleFinder2d finder(ugrid, index, DataLocationEnum::LOC_POINTS);

  // The crossings up to the first piece outside of the extractor's cells, less any repeats:
  // what FindWhereStepLeaves goes by.
  auto cut = [](XmUGrid2dPolylineDataExtractor& a_extractor, const VecPt3d& a_step) {
    a_extractor.SetPolyline(a_step);
    const VecPt3d found = a_extractor.GetExtractLocations();
    VecPt3d crossings(1, found.front());
    VecInt idxs;
    VecDbl weights;
    for (const Pt3d& pt : found)
    {
      const Pt3d& last = crossings.back();
      if (EQ_TOL(pt.x, last.x, XM_ZERO_TOL) && EQ_TOL(pt.y, last.y, XM_ZERO_TOL))
        continue;
      const Pt3d middle((pt.x + last.x) / 2, (pt.y + last.y) / 2, 0);
      if (a_extractor.GetDataExtractor()->GetUGridTriangles()->GetIntersectedCell(middle, idxs,
                                                                                  weights) < 0)
        break;
      crossings.push_back(pt);
    }
    return crossings;
  };

  const int stepCount = 3000;
  int leavingSteps = 0;
  for (int i = 0; i < stepCount; ++i)
  {
    const VecInt corners =
      ugrid->GetCellPoints(static_cast<int>(unit(random) * ugrid->GetCellCount()));
    const Pt3d &corner0 = points[corners[0]], &corner1 = points[corners[1]],
               &corner2 = points[corners[2]];
    const double angle = 2 * XM_PI * unit(random);
    const double length = i % 10 == 0 ? 30 * unit(random) : 2 * unit(random);
    const Pt3d away(length * cos(angle), length * sin(angle), 0);
    VecPt3d step;
    switch (i % 6)
    {
    case 0: // from inside a cell
      step = {(corner0 + corner1 + corner2) / 3.0, (corner0 + corner1 + corner2) / 3.0 + away};
      break;
    case 5: // past a corner, missing it by 1e-8 to 1e-3
    {
      const double miss = pow(10, -8 + 5 * unit(random));
      const Pt3d aside(-miss * sin(angle), miss * cos(angle), 0);
      step = {corner0 + aside - away / 2.0, corner0 + aside + away / 2.0};
      break;
    }
    case 1: // from an edge
      step = {(corner0 + corner1) / 2.0, (corner0 + corner1) / 2.0 + away};
      break;
    case 2: // from a corner
      step = {corner0, corner0 + away};
      break;
    case 3: // along an edge
      step = {corner0, corner0 + (corner1 - corner0) * (2 * unit(random) + .1)};
      break;
    default: // from corner to corner
      step = {corner0, corner2};
      break;
    }

    BSHP<XmUGrid2dPolylineDataExtractor> nearby = XmUGrid2dPolylineDataExtractor::New(
      iGridAlongStep(*ugrid, *index, finder, step[0], step[1]), DataLocationEnum::LOC_POINTS);
    const VecPt3d expected = cut(*whole, step);
    TS_ASSERT_DELTA_VECPT3D(expected, cut(*nearby, step), 1e-9);
    if (Mdist(expected.back().x, expected.back().y, step[1].x, step[1].y) > XM_ZERO_TOL)
      ++leavingSteps;
  }
  TS_ASSERT(leavingSteps > stepCount / 10); // or there was nothing to compare
} // XmGridTraceUnitTests::testNearbyCellsCutAStepWhereTheWholeGridDoes
//------------------------------------------------------------------------------
/// \brief Verifies the field is what xmsextractor interpolates over the whole grid.
///
/// XmUGrid2dDataExtractor is what the tracer used to hold each step's x and y in, and stands
/// here as the reference: for data on points and on cells, whose values at the points are
/// averages of the active cells around them, with activity on either, on neither, and of no
/// stated location, which is ignored. The time steps differ in activity, or do not, so that
/// one search serves both. The answers have to be the same to the last bit.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testFieldIsWhatTheWholeGridsExtractorGives()
{
  const int side = 20;
  std::mt19937 random(23);
  std::uniform_real_distribution<double> unit(0, 1);
  std::shared_ptr<XmUGrid> ugrid = iDistortedGrid(side, random);
  VecPt3d pts;
  for (int i = 0; i < 1000; ++i)
    pts.push_back({500000 + side * unit(random), 4000000 + side * unit(random), 0});

  auto countAt = [&](DataLocationEnum a_loc) {
    return a_loc == DataLocationEnum::LOC_POINTS ? ugrid->GetPointCount() : ugrid->GetCellCount();
  };
  // Whether each location is active, most being so.
  auto someActivity = [&](DataLocationEnum a_loc) {
    DynBitset activity(countAt(a_loc));
    for (size_t i = 0; i < activity.size(); ++i)
      activity[i] = unit(random) < .9;
    return activity;
  };
  // One component of the field at pts, as the extractor gives it.
  auto extract = [&](const VecPt3d& a_vectors, double Pt3d::*a_component, DataLocationEnum a_loc,
                     const DynBitset& a_activity, DataLocationEnum a_activityLoc) {
    VecFlt scalars;
    for (const Pt3d& vector : a_vectors)
      scalars.push_back(static_cast<float>(vector.*a_component));
    BSHP<XmUGrid2dDataExtractor> extractor = XmUGrid2dDataExtractor::New(ugrid);
    extractor->SetNoDataValue(XM_NODATA);
    if (a_loc == DataLocationEnum::LOC_POINTS)
      extractor->SetGridPointScalars(scalars, a_activity, a_activityLoc);
    else
      extractor->SetGridCellScalars(scalars, a_activity, a_activityLoc);
    extractor->SetExtractLocations(pts);
    VecFlt values;
    extractor->ExtractData(values);
    return values;
  };

  for (const DataLocationEnum loc : {DataLocationEnum::LOC_POINTS, DataLocationEnum::LOC_CELLS})
  {
    for (const DataLocationEnum activityLoc :
         {DataLocationEnum::LOC_POINTS, DataLocationEnum::LOC_CELLS, DataLocationEnum::LOC_UNKNOWN})
    {
      for (const bool sameActivity : {true, false})
      {
        const std::string which =
          std::string(loc == DataLocationEnum::LOC_POINTS ? "data on points" : "data on cells") +
          (activityLoc == DataLocationEnum::LOC_POINTS  ? ", activity on points"
           : activityLoc == DataLocationEnum::LOC_CELLS ? ", activity on cells"
                                                        : ", activity of no location") +
          (sameActivity ? ", the same" : ", different");
        const DynBitset activity1 = someActivity(activityLoc);
        const DynBitset activity2 = sameActivity ? activity1 : someActivity(activityLoc);
        VecPt3d vectors1, vectors2;
        for (int i = 0; i < countAt(loc); ++i)
        {
          vectors1.push_back({unit(random), unit(random), 0});
          vectors2.push_back({unit(random), unit(random), 0});
        }
        BSHP<XmGridTrace> tracer = XmGridTrace::New(ugrid);
        tracer->AddGridScalarsAtTime(vectors1, loc, activity1, activityLoc, 0);
        tracer->AddGridScalarsAtTime(vectors2, loc, activity2, activityLoc, 10);
        VecPt3d at1, at2, field1, field2;
        tracer->SampleVectors(pts, 0, at1, field1);
        tracer->SampleVectors(pts, 10, at2, field2);

        const VecFlt x1 = extract(vectors1, &Pt3d::x, loc, activity1, activityLoc);
        const VecFlt y1 = extract(vectors1, &Pt3d::y, loc, activity1, activityLoc);
        const VecFlt x2 = extract(vectors2, &Pt3d::x, loc, activity2, activityLoc);
        const VecFlt y2 = extract(vectors2, &Pt3d::y, loc, activity2, activityLoc);
        VecPt3d expectedAt, expected1, expected2;
        for (size_t i = 0; i < pts.size(); ++i)
        {
          if (x1[i] == XM_NODATA || x2[i] == XM_NODATA)
            continue;
          expectedAt.push_back(pts[i]);
          expected1.push_back({x1[i], y1[i], 0});
          expected2.push_back({x2[i], y2[i], 0});
        }
        TSM_ASSERT(which, expectedAt.size() > pts.size() / 3);
        TSM_ASSERT(which, expectedAt.size() < pts.size());
        TSM_ASSERT_EQUALS(which, expectedAt, at1);
        TSM_ASSERT_EQUALS(which, expectedAt, at2);
        TSM_ASSERT_EQUALS(which, expected1, field1);
        TSM_ASSERT_EQUALS(which, expected2, field2);
      }
    }
  }
} // XmGridTraceUnitTests::testFieldIsWhatTheWholeGridsExtractorGives
//------------------------------------------------------------------------------
/// \brief Verifies a time step that is not the grid's size is refused, whichever array it is,
///        and leaves the ones already loaded as they were.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testTimeStepOfTheWrongSizeIsRefused()
{
  std::shared_ptr<XmUGrid> ugrid = iCreateTwoTriangleUGrid(); // 4 points and 2 cells
  BSHP<XmGridTrace> tracer = XmGridTrace::New(ugrid);
  const DataLocationEnum onPoints = DataLocationEnum::LOC_POINTS;
  const DataLocationEnum onCells = DataLocationEnum::LOC_CELLS;
  tracer->AddGridScalarsAtTime(VecPt3d(4, {1, 0, 0}), onPoints, DynBitset(), onPoints, 0);
  tracer->AddGridScalarsAtTime(VecPt3d(4, {3, 0, 0}), onPoints, DynBitset(), onPoints, 10);

  const DynBitset three(3);
  auto message = [&](int a_scalarCount, DataLocationEnum a_scalarLoc, const DynBitset& a_activity,
                     DataLocationEnum a_activityLoc) {
    try
    {
      tracer->AddGridScalarsAtTime(VecPt3d(a_scalarCount, {9, 9, 0}), a_scalarLoc, a_activity,
                                   a_activityLoc, 20);
    }
    catch (const std::invalid_argument& e)
    {
      return std::string(e.what());
    }
    return std::string("not refused");
  };
  TS_ASSERT_EQUALS("Invalid point scalar size in 2D data extractor.",
                   message(2, onPoints, DynBitset(), onPoints));
  TS_ASSERT_EQUALS("Invalid cell scalar size in 2D data extractor.",
                   message(4, onCells, DynBitset(), onPoints));
  TS_ASSERT_EQUALS("Invalid point activity size in 2D data extractor.",
                   message(4, onPoints, three, onPoints));
  TS_ASSERT_EQUALS("Invalid cell activity size in 2D data extractor.",
                   message(4, onPoints, three, onCells));

  VecPt3d at, field;
  tracer->SampleVectors({{.5, .25, 0}}, 5, at, field);
  TS_ASSERT_DELTA_VECPT3D(VecPt3d({{2, 0, 0}}), field, 1e-9);
} // XmGridTraceUnitTests::testTimeStepOfTheWrongSizeIsRefused
//------------------------------------------------------------------------------
/// \brief Verifies SampleVectors reports the field at points it never traces.
///
/// The caller draws a glyph per reported point, so the two properties that matter are that
/// a point it cannot place is absent rather than reported with a marker value, and that the
/// two arrays stay paired across that absence.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testSampleVectorsReportsTheFieldWithoutTracing()
{
  BSHP<XmGridTrace> tracer;
  iCreateDefaultSingleCell(tracer);

  // The miss is in the middle, not at the end. An implementation that stopped at the first
  // point it could not place would drop the third point too; one that let the two outputs
  // slip would pair the third point with the second's vector.
  const VecPt3d pts = {{.5, .5, 0}, {-1, -1, 0}, {.25, .75, 0}};
  VecPt3d sampledPts, sampled;
  tracer->SampleVectors(pts, 0.0, sampledPts, sampled);

  TS_ASSERT_EQUALS(size_t(2), sampledPts.size());
  TS_ASSERT_EQUALS(size_t(2), sampled.size());

  // The points that survived are the caller's own, echoed unchanged and in order -- which
  // is what lets a glyph be drawn without consulting the input at all.
  TS_ASSERT_DELTA(pts[0].x, sampledPts[0].x, 1e-12);
  TS_ASSERT_DELTA(pts[0].y, sampledPts[0].y, 1e-12);
  TS_ASSERT_DELTA(pts[2].x, sampledPts[1].x, 1e-12);
  TS_ASSERT_DELTA(pts[2].y, sampledPts[1].y, 1e-12);

  TS_ASSERT_DELTA(1.0, sampled[0].x, 1e-12);
  TS_ASSERT_DELTA(1.0, sampled[0].y, 1e-12);
  TS_ASSERT_DELTA(1.0, sampled[1].x, 1e-12);
  TS_ASSERT_DELTA(1.0, sampled[1].y, 1e-12);

  // Written, not left as the caller had it: the tracer is two-dimensional. Unrolled rather
  // than looped so a failure names which vector it was.
  TS_ASSERT_DELTA(0.0, sampled[0].z, 1e-12);
  TS_ASSERT_DELTA(0.0, sampled[1].z, 1e-12);

  // Agrees with what tracing interpolates at the same point. This is the whole reason to
  // reuse the tracer's own search rather than sample an extractor alongside it -- if the
  // two could disagree, a glyph and the path leaving it would start from different fields.
  const VecPt3d seeds = {{.5, .5, 0}};
  tracer->StartTraces(seeds, {0.0});
  tracer->ContinueTraces();
  VecDbl magnitudes;
  tracer->GetSeedMagnitudes(magnitudes);
  TS_ASSERT_EQUALS(size_t(1), magnitudes.size());
  // sqrt(2) written out rather than recomputed from sampled[0]: that vector is pinned to
  // (1, 1) ten lines above, and deriving the expected value from the same output it is
  // compared against would let both sides be wrong together.
  TS_ASSERT_DELTA(sqrt(2.0), magnitudes[0], 1e-12);

  // The multiplier scales how far the tracer steps, not what the field measures. If it
  // leaked in here, a caller would size its glyphs by a tracing parameter.
  BSHP<XmGridTrace> scaled;
  iCreateDefaultSingleCell(scaled);
  scaled->SetVectorMultiplier(5.0);
  VecPt3d scaledPts, scaledSampled;
  scaled->SampleVectors(seeds, 0.0, scaledPts, scaledSampled);
  TS_ASSERT_EQUALS(size_t(1), scaledSampled.size());
  TS_ASSERT_DELTA(1.0, scaledSampled[0].x, 1e-12);
  TS_ASSERT_DELTA(1.0, scaledSampled[0].y, 1e-12);
} // XmGridTraceUnitTests::testSampleVectorsReportsTheFieldWithoutTracing
//------------------------------------------------------------------------------
/// \brief Verifies SampleVectors blends the two loaded time steps at the given time.
///
/// A glyph is drawn for the time the user is looking at, which is rarely a time step's own
/// time. Sampling the first loaded step regardless would draw the whole animation from one
/// instant of the field -- the defect that supplying paths exists to avoid, reappearing in
/// the glyphs themselves.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testSampleVectorsBlendsBetweenTimeSteps()
{
  BSHP<XmGridTrace> tracer;
  DynBitset activity;
  iCreateBareDefaultGrid(tracer, activity);

  const VecPt3d slow = {{1, 0, 0}, {1, 0, 0}, {1, 0, 0}, {1, 0, 0}};
  const VecPt3d fast = {{3, 0, 0}, {3, 0, 0}, {3, 0, 0}, {3, 0, 0}};
  tracer->AddGridScalarsAtTime(slow, DataLocationEnum::LOC_POINTS, activity,
                               DataLocationEnum::LOC_POINTS, 0.0);
  tracer->AddGridScalarsAtTime(fast, DataLocationEnum::LOC_POINTS, activity,
                               DataLocationEnum::LOC_POINTS, 10.0);

  const VecPt3d pt = {{.5, .5, 0}};
  VecPt3d keptStart, keptMiddle, keptEnd, atStart, atMiddle, atEnd;
  tracer->SampleVectors(pt, 0.0, keptStart, atStart);
  tracer->SampleVectors(pt, 5.0, keptMiddle, atMiddle);
  tracer->SampleVectors(pt, 10.0, keptEnd, atEnd);

  // Size first: the point is on the grid at every one of these times, so an empty result
  // is a regression, and reading [0] of one would report a garbage value rather than say so.
  TS_ASSERT_EQUALS(size_t(1), atStart.size());
  TS_ASSERT_EQUALS(size_t(1), atMiddle.size());
  TS_ASSERT_EQUALS(size_t(1), atEnd.size());
  TS_ASSERT_DELTA(1.0, atStart[0].x, 1e-12);
  TS_ASSERT_DELTA(2.0, atMiddle[0].x, 1e-12);
  TS_ASSERT_DELTA(3.0, atEnd[0].x, 1e-12);

  // Outside the window the field is not known, and the blend does not degrade into an
  // extrapolation there -- its weights stop summing to one. Both ends report the nearer
  // step, which is where a trace given the same time comes to rest. Without the clamp the
  // later time reports 7.0: neither field, neither step, and no warning.
  VecPt3d keptPastEnd, keptBeforeStart, pastEnd, beforeStart;
  tracer->SampleVectors(pt, 20.0, keptPastEnd, pastEnd);
  tracer->SampleVectors(pt, -10.0, keptBeforeStart, beforeStart);
  TS_ASSERT_EQUALS(size_t(1), pastEnd.size());
  TS_ASSERT_EQUALS(size_t(1), beforeStart.size());
  TS_ASSERT_DELTA(3.0, pastEnd[0].x, 1e-12);
  TS_ASSERT_DELTA(1.0, beforeStart[0].x, 1e-12);
  // Clamping keeps the point, so the kept arrays track the vectors at both ends too.
  TS_ASSERT_EQUALS(size_t(1), keptPastEnd.size());
  TS_ASSERT_EQUALS(size_t(1), keptBeforeStart.size());
} // XmGridTraceUnitTests::testSampleVectorsBlendsBetweenTimeSteps
//------------------------------------------------------------------------------
/// \brief Verifies SampleVectors reports no data when a second time step is missing.
///
/// Documented in three places and asserted in none until now. A caller matches these rows
/// to glyphs by position, so the one-entry-per-point shape has to survive the refusal as
/// much as it survives a miss -- and the refusal is the state every tracer passes through
/// on its way to being usable, not an exotic one.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testSampleVectorsNeedsTwoTimeSteps()
{
  BSHP<XmGridTrace> tracer;
  DynBitset activity;
  iCreateBareDefaultGrid(tracer, activity);

  const VecPt3d pts = {{.5, .5, 0}, {.25, .75, 0}};
  VecPt3d sampledPts, sampled;

  // No time steps at all.
  tracer->SampleVectors(pts, 0.0, sampledPts, sampled);
  TS_ASSERT_EQUALS(size_t(0), sampledPts.size());
  TS_ASSERT_EQUALS(size_t(0), sampled.size());

  // One is still not two: the blend has nothing to blend against.
  const VecPt3d field = {{1, 0, 0}, {1, 0, 0}, {1, 0, 0}, {1, 0, 0}};
  tracer->AddGridScalarsAtTime(field, DataLocationEnum::LOC_POINTS, activity,
                               DataLocationEnum::LOC_POINTS, 0.0);
  tracer->SampleVectors(pts, 0.0, sampledPts, sampled);
  TS_ASSERT_EQUALS(size_t(0), sampledPts.size());
  TS_ASSERT_EQUALS(size_t(0), sampled.size());
} // XmGridTraceUnitTests::testSampleVectorsNeedsTwoTimeSteps
//------------------------------------------------------------------------------
/// \brief Verifies the points SampleVectors keeps are the seeds a trace will accept.
///
/// A caller following the flow traces from the same positions it draws glyphs at, so the
/// two answers have to be the same set. Both come from GetVectorAtLocationAndTime and both
/// test its result for XM_NODATA -- StepTrace to refuse the seed as SEED_NOT_TRACEABLE,
/// SampleVectors to leave the point out -- and this pins that agreement rather than
/// leaving it as a coincidence of two call sites.
///
/// The inactive cell is the case worth stating: it is not off-grid, so a hit test that
/// only asked whether a point lands inside the mesh would keep it and then hand the caller
/// a seed that traces nothing.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testSampleVectorsKeepsOnlyTraceableSeeds()
{
  BSHP<XmGridTrace> tracer;
  iCreateDefaultTwoCell(tracer);

  // Two quads side by side. The second is inactive in both loaded steps, so a point in it
  // has no field even though it is inside the grid.
  //
  // The helper has already loaded steps at 0 and 10. AddGridScalarsAtTime keeps only the
  // last two, so the pair below displaces them entirely and the loaded window becomes
  // [20, 30] -- which is why the sampling and the tracing below both use 20.
  const VecPt3d scalars = {{1, 0, 0}, {1, 0, 0}};
  DynBitset activity;
  activity.push_back(true);
  activity.push_back(false);
  tracer->AddGridScalarsAtTime(scalars, DataLocationEnum::LOC_CELLS, activity,
                               DataLocationEnum::LOC_CELLS, 20.0);
  tracer->AddGridScalarsAtTime(scalars, DataLocationEnum::LOC_CELLS, activity,
                               DataLocationEnum::LOC_CELLS, 30.0);

  // In the active cell, in the inactive one, and off the grid entirely.
  const VecPt3d pts = {{.5, .5, 0}, {1.5, .5, 0}, {-1, -1, 0}};
  VecPt3d keptPts, vectors;
  tracer->SampleVectors(pts, 20.0, keptPts, vectors);

  TS_ASSERT_EQUALS(size_t(1), keptPts.size());
  TS_ASSERT_DELTA(pts[0].x, keptPts[0].x, 1e-12);
  TS_ASSERT_DELTA(pts[0].y, keptPts[0].y, 1e-12);

  // The same three as seeds: only the one SampleVectors kept produces a path.
  tracer->StartTraces(pts, {20.0, 20.0, 20.0});
  tracer->ContinueTraces();
  std::vector<VecPt3d> traces;
  std::vector<VecDbl> times;
  std::vector<XmGridTraceExitEnum> reasons;
  tracer->GetTraceResults(traces, times, reasons);
  TS_ASSERT_EQUALS(size_t(3), traces.size());
  TS_ASSERT(!traces[0].empty());
  TS_ASSERT(traces[1].empty());
  TS_ASSERT(traces[2].empty());
  TS_ASSERT_EQUALS(GTEXIT_SEED_NOT_TRACEABLE, reasons[1]);
  TS_ASSERT_EQUALS(GTEXIT_SEED_NOT_TRACEABLE, reasons[2]);
} // XmGridTraceUnitTests::testSampleVectorsKeepsOnlyTraceableSeeds
//------------------------------------------------------------------------------
/// \brief One seed traced through a series of time steps.
//------------------------------------------------------------------------------
struct SeriesTrace
{
  VecPt3d m_trace;                                   ///< positions
  VecDbl m_times;                                    ///< times, parallel to m_trace
  XmGridTraceExitEnum m_reason = GTEXIT_NOT_STARTED; ///< why it stopped
};
//------------------------------------------------------------------------------
/// \brief Traces one seed through a series of time steps on an 11 x 11 grid of unit cells,
///        loading each step only as the trace asks for it, as next_ms does.
///
/// The max change distance is half a cell, which is how next_ms sizes it, and nothing else is
/// set: the tests using this are about what the tracer does with its own defaults.
/// \param[in] a_field The x speed of the field at a grid point location, per time step
/// \param[in] a_stepCount How many time steps to supply
/// \param[in] a_stepSpan The time between consecutive steps; the first is at time 0
/// \param[in] a_seed Where the trace starts; it is released at time 0
/// \param[in] a_configure If given, applied to the tracer after the max change distance
/// \return the trace, its times and why it stopped
//------------------------------------------------------------------------------
SeriesTrace iTraceSeries(const std::function<double(int, const Pt3d&)>& a_field,
                         int a_stepCount,
                         double a_stepSpan,
                         const Pt3d& a_seed,
                         const std::function<void(XmGridTrace&)>& a_configure = {})
{
  BenchmarkGrid grid = iBuildBenchmarkGrid(11, 11.0);
  BSHP<XmGridTrace> tracer = XmGridTrace::New(grid.m_ugrid);
  tracer->SetMaxChangeDistance(0.5);
  if (a_configure)
    a_configure(*tracer);
  const DynBitset allActive;
  auto load = [&](int a_step) {
    VecPt3d vectors;
    for (const auto& pt : grid.m_points)
      vectors.push_back({a_field(a_step, pt), 0.0, 0.0});
    tracer->AddGridScalarsAtTime(vectors, DataLocationEnum::LOC_POINTS, allActive,
                                 DataLocationEnum::LOC_POINTS, a_step * a_stepSpan);
  };
  load(0);
  load(1);
  tracer->StartTraces({a_seed}, {0.0});
  int next = 2;
  while (tracer->ContinueTraces() > 0 && next < a_stepCount)
    load(next++);

  std::vector<VecPt3d> traces;
  std::vector<VecDbl> times;
  std::vector<XmGridTraceExitEnum> reasons;
  tracer->GetTraceResults(traces, times, reasons);
  SeriesTrace result;
  result.m_trace = traces[0];
  result.m_times = times[0];
  result.m_reason = reasons[0];
  return result;
} // iTraceSeries
//------------------------------------------------------------------------------
/// \brief Asserts that one vector which is not a speed does not set the field's speed scale.
///
/// Still is relative to the fastest speed in the loaded steps. Counting a vector interpolation
/// can never reach, or a marker that is no velocity at all, would let one placeholder make every
/// real speed look still. The field here is 1e-5 on an 11 x 11 grid of unit cells but for one
/// placeholder, which should be at least 1e11 times that; counted, it would put the still speed
/// at 100 times the field, and the seed -- nowhere near the placeholder -- would stop at its
/// first step with GTEXIT_ZERO_VELOCITY.
/// \param[in] a_loc Where the field and its activity are, LOC_POINTS or LOC_CELLS
/// \param[in] a_placeholder The vector that is not a speed
/// \param[in] a_active Whether the placeholder's point or cell is active
//------------------------------------------------------------------------------
void iCheckPlaceholderSetsNoPeak(DataLocationEnum a_loc, const Pt3d& a_placeholder, bool a_active)
{
  BenchmarkGrid grid = iBuildBenchmarkGrid(11, 11.0);
  BSHP<XmGridTrace> tracer = XmGridTrace::New(grid.m_ugrid);
  tracer->SetMaxChangeDistance(0.5);

  // Point or cell (10, 10) holds the placeholder; both are row major.
  const int perSide = a_loc == DataLocationEnum::LOC_POINTS ? 12 : 11;
  const int placeholder = 10 * perSide + 10;
  VecPt3d vectors(perSide * perSide, Pt3d(1e-5, 0.0, 0.0));
  vectors[placeholder] = a_placeholder;
  DynBitset activity(vectors.size());
  activity.set();
  activity[placeholder] = a_active;
  for (const double time : {0.0, 1e4})
    tracer->AddGridScalarsAtTime(vectors, a_loc, activity, a_loc, time);

  tracer->StartTraces({{0.5, 5.5, 0.0}}, {0.0});
  tracer->ContinueTraces();
  std::vector<VecPt3d> traces;
  std::vector<VecDbl> times;
  std::vector<XmGridTraceExitEnum> reasons;
  tracer->GetTraceResults(traces, times, reasons);
  std::ostringstream which;
  which << (a_loc == DataLocationEnum::LOC_POINTS ? "point" : "cell") << " placeholder ("
        << a_placeholder.x << ", " << a_placeholder.y << ")";
  TSM_ASSERT_EQUALS(which.str(), (int)GTEXIT_WAITING_FOR_TIME_STEP, (int)reasons[0]);
  // 1e-6 rather than tighter: the tracer holds the field as float, and 1e-5f is short of
  // 1e-5 by a few parts in 1e8.
  TSM_ASSERT_DELTA(which.str(), 0.6, traces[0].back().x, 1e-6);
} // iCheckPlaceholderSetsNoPeak
//------------------------------------------------------------------------------
/// \brief Asserts two traces follow the same path, with b's times a_timeScale times a's.
/// \param[in] a_a One trace
/// \param[in] a_b The other, on a time axis a_timeScale times finer
/// \param[in] a_timeScale How many of b's time units make one of a's
//------------------------------------------------------------------------------
void iAssertSamePath(const SeriesTrace& a_a, const SeriesTrace& a_b, double a_timeScale)
{
  TS_ASSERT_EQUALS((int)a_a.m_reason, (int)a_b.m_reason);
  TS_ASSERT_EQUALS(a_a.m_trace.size(), a_b.m_trace.size());
  if (a_a.m_trace.size() != a_b.m_trace.size())
    return;
  for (size_t i = 0; i < a_a.m_trace.size(); ++i)
  {
    TS_ASSERT_DELTA(a_a.m_trace[i].x, a_b.m_trace[i].x, 1e-6);
    TS_ASSERT_DELTA(a_a.m_trace[i].y, a_b.m_trace[i].y, 1e-6);
    TS_ASSERT_DELTA(a_a.m_times[i], a_b.m_times[i] / a_timeScale, 1e-6 * (1 + a_a.m_times[i]));
  }
} // iAssertSamePath
//------------------------------------------------------------------------------
/// \brief With no initial delta time set, the first step covers the max change distance.
///
/// A fixed first step is a time, and the tracer is never told what unit time is in. Derived
/// from max change distance -- a length in the grid's own units -- it means the same thing on
/// every time axis. A positive initial delta time still fixes it, and with no max change
/// distance there is no length to derive from, so the old 1.0 remains the fallback.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testInitialDeltaTimeIsDerivedByDefault()
{
  BenchmarkGrid grid = iBuildBenchmarkGrid(11, 11.0);
  const DynBitset allActive;
  const VecPt3d vectors(grid.m_points.size(), Pt3d(0.01, 0, 0));
  auto firstStep = [&](double a_initialDeltaTime, double a_maxChangeDistance) {
    BSHP<XmGridTrace> tracer = XmGridTrace::New(grid.m_ugrid);
    TS_ASSERT(tracer->GetInitialDeltaTime() <= 0); // derived unless set
    tracer->SetInitialDeltaTime(a_initialDeltaTime);
    TS_ASSERT_EQUALS(a_initialDeltaTime, tracer->GetInitialDeltaTime());
    tracer->SetMaxChangeDistance(a_maxChangeDistance);
    tracer->AddGridScalarsAtTime(vectors, DataLocationEnum::LOC_POINTS, allActive,
                                 DataLocationEnum::LOC_POINTS, 0.0);
    tracer->AddGridScalarsAtTime(vectors, DataLocationEnum::LOC_POINTS, allActive,
                                 DataLocationEnum::LOC_POINTS, 1000.0);
    VecPt3d trace;
    VecDbl times;
    tracer->TracePoint({0.5, 5.5, 0}, 0.0, trace, times);
    TS_ASSERT(trace.size() >= 2);
    return trace.size() >= 2 ? times[1] - times[0] : -1.0;
  };

  // 0.5 over a speed of 0.01: the step that covers exactly the max change distance.
  TS_ASSERT_DELTA(50.0, firstStep(-1, 0.5), 1e-6);
  TS_ASSERT_DELTA(50.0, firstStep(0, 0.5), 1e-6);
  TS_ASSERT_DELTA(2.0, firstStep(2, 0.5), 1e-12);
  TS_ASSERT_DELTA(1.0, firstStep(-1, -1), 1e-12);
} // XmGridTraceUnitTests::testInitialDeltaTimeIsDerivedByDefault
//------------------------------------------------------------------------------
/// \brief A uniformly slow field traces, and traces the same on an axis in days or seconds.
///
/// The zero-velocity test used to be an absolute 1e-4 in whatever units the field was in. A
/// groundwater-like 1e-5 per day fell under it everywhere, so every trace ended at its first
/// step with ZERO_VELOCITY. Still is now relative to the fastest the field gets, so a field
/// that is slow everywhere is simply a field, and restating it per second instead of per day
/// changes nothing but the time labels.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testSlowSteadyFieldTraces()
{
  const double perDay = 1e-5, secondsPerDay = 86400;
  const int stepCount = 12;
  SeriesTrace days = iTraceSeries([&](int, const Pt3d&) { return perDay; }, stepCount, 1.0,
                                  {0.5, 5.5, 0});
  SeriesTrace seconds = iTraceSeries([&](int, const Pt3d&) { return perDay / secondsPerDay; },
                                     stepCount, secondsPerDay, {0.5, 5.5, 0});

  // It ran to the end of the series, so it is waiting for more, not stopped.
  TS_ASSERT_EQUALS((int)GTEXIT_WAITING_FOR_TIME_STEP, (int)days.m_reason);
  TS_ASSERT_EQUALS(stepCount, (int)days.m_trace.size());
  TS_ASSERT_DELTA(0.5 + 11 * perDay, days.m_trace.back().x, 1e-9);
  TS_ASSERT_DELTA(11.0, days.m_times.back(), 1e-9);
  iAssertSamePath(days, seconds, secondsPerDay);
} // XmGridTraceUnitTests::testSlowSteadyFieldTraces
//------------------------------------------------------------------------------
/// \brief A trace released into a field spinning up from rest follows it, on any time axis.
///
/// The field is still at the first time step and moving at the second, a day later. On an axis
/// in seconds the trace used to take a fixed first step of one second, find the field still
/// barely moving -- one 86400th of the way up -- and end with ZERO_VELOCITY where it was
/// released. The field is still at that moment but not at the second step, so now the
/// particle holds until the field picks up, and the first step is sized by max change
/// distance rather than fixed in time units.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testColdStartOnWideWindowTraces()
{
  const double secondsPerDay = 86400;
  auto spinUp = [](double a_speed) {
    return [a_speed](int a_step, const Pt3d&) { return a_step == 0 ? 0.0 : a_speed; };
  };
  // One metre per second, stated per second and per day.
  SeriesTrace seconds = iTraceSeries(spinUp(1.0), 2, secondsPerDay, {0.5, 5.5, 0});
  SeriesTrace days = iTraceSeries(spinUp(secondsPerDay), 2, 1.0, {0.5, 5.5, 0});

  // Accelerating east from rest, it crosses the grid and leaves it well inside the day, then
  // coasts on east until the day is out.
  TS_ASSERT_EQUALS((int)GTEXIT_WAITING_FOR_TIME_STEP, (int)seconds.m_reason);
  TS_ASSERT(seconds.m_trace.size() > 3);
  if (seconds.m_trace.size() > 3)
  {
    const Pt3d& crossing = seconds.m_trace[seconds.m_trace.size() - 2];
    TS_ASSERT_DELTA(11.0, crossing.x, 1e-6);
    TS_ASSERT_DELTA(5.5, crossing.y, 1e-6);
    TS_ASSERT(seconds.m_times[seconds.m_times.size() - 2] < secondsPerDay);
  }
  TS_ASSERT_DELTA(5.5, seconds.m_trace.back().y, 1e-6);
  TS_ASSERT_DELTA(secondsPerDay, seconds.m_times.back(), 1e-6);
  iAssertSamePath(days, seconds, secondsPerDay);
} // XmGridTraceUnitTests::testColdStartOnWideWindowTraces
//------------------------------------------------------------------------------
/// \brief A field still under the particle at both loaded steps still ends the trace.
///
/// The field runs east over the west of the grid and is still from x = 4 on, the same at both
/// steps. A seed in the still part never moves, and one released in the moving part coasts
/// into the still part and stops there -- ZERO_VELOCITY is still terminal when the stillness
/// is not passing. Scaling the field down by a million, and time up to match, changes nothing:
/// still is relative to the field, where the old absolute 1e-4 would have stopped the slow
/// field's moving seed on its first step.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testStillSteadyFieldStopsTrace()
{
  auto stagnant = [](double a_speed) {
    return [a_speed](int, const Pt3d& a_pt) { return a_pt.x < 3.5 ? a_speed : 0.0; };
  };
  for (double speed : {1.0, 1e-6})
  {
    SeriesTrace still = iTraceSeries(stagnant(speed), 2, 100 / speed, {8, 5.5, 0});
    TS_ASSERT_EQUALS((int)GTEXIT_ZERO_VELOCITY, (int)still.m_reason);
    TS_ASSERT_DELTA(8.0, still.m_trace.back().x, 1e-12);
    TS_ASSERT_DELTA(5.5, still.m_trace.back().y, 1e-12);
  }

  SeriesTrace fast = iTraceSeries(stagnant(1.0), 2, 100, {0.5, 5.5, 0});
  SeriesTrace slow = iTraceSeries(stagnant(1e-6), 2, 1e8, {0.5, 5.5, 0});
  TS_ASSERT_EQUALS((int)GTEXIT_ZERO_VELOCITY, (int)fast.m_reason);
  TS_ASSERT(fast.m_trace.back().x > 3.9); // it reached the still part before stopping
  iAssertSamePath(fast, slow, 1e6);
} // XmGridTraceUnitTests::testStillSteadyFieldStopsTrace
//------------------------------------------------------------------------------
/// \brief A field that goes still only in passing leaves the trace waiting, not ended.
///
/// A uniform eastward field winds down to nothing at the second time step and back up by the
/// third, like a tide through slack water. The particle is under a still field at the end of
/// the first window, which used to end the trace with ZERO_VELOCITY although the field had
/// been moving at the first step and would move again. It is not still at both loaded steps,
/// so the particle holds instead, the window ends it with WAITING_FOR_TIME_STEP, and the third
/// step carries it on.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testPassingCalmWaitsInsteadOfStopping()
{
  auto slack = [](int a_step, const Pt3d&) { return a_step == 1 ? 0.0 : 0.1; };
  // Positions are only asserted to have advanced. How far is the explicit Euler stepping's
  // business, and in a field changing this fast in time it is coarse: nothing sizes the steps
  // against the field's change over time except the window's own end.
  SeriesTrace firstWindow = iTraceSeries(slack, 2, 10.0, {0.5, 5.5, 0});
  TS_ASSERT_EQUALS((int)GTEXIT_WAITING_FOR_TIME_STEP, (int)firstWindow.m_reason);
  TS_ASSERT_DELTA(10.0, firstWindow.m_times.back(), 1e-9);
  TS_ASSERT(firstWindow.m_trace.back().x > 0.9);

  SeriesTrace bothWindows = iTraceSeries(slack, 3, 10.0, {0.5, 5.5, 0});
  TS_ASSERT_EQUALS((int)GTEXIT_WAITING_FOR_TIME_STEP, (int)bothWindows.m_reason);
  TS_ASSERT_DELTA(20.0, bothWindows.m_times.back(), 1e-9);
  TS_ASSERT(bothWindows.m_trace.back().x > firstWindow.m_trace.back().x + 0.1);
} // XmGridTraceUnitTests::testPassingCalmWaitsInsteadOfStopping
//------------------------------------------------------------------------------
/// \brief Verifies what a flow reversal whose slack falls between loaded steps does.
///
/// The step that straddles the slack sees the flow turn back on itself, which is a sharp turn
/// like any other, so it is halved. Each accepted half lands nearer the slack, until the
/// velocity it starts from is still and the direction test no longer applies. Whether the
/// halving gets that close first depends on min delta time: with a small one the trace crosses
/// and follows the flow back, and with the default of 1 it runs out and stops. The second case
/// pins a known limitation -- min delta time is in time units the tracer is never told, as the
/// first step used to be -- so a change to that default is expected to change it.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testReversalBetweenStepsDependsOnMinDeltaTime()
{
  // +1 at time 0 and -1 at time 12: under linear time interpolation the slack is at time 6,
  // halfway through the only window.
  auto reversal = [](int a_step, const Pt3d&) { return a_step == 0 ? 1.0 : -1.0; };

  SeriesTrace crosses = iTraceSeries(reversal, 2, 12.0, {5.5, 5.5, 0},
                                     [](XmGridTrace& a_tracer) { a_tracer.SetMinDeltaTime(0.0); });
  TS_ASSERT_EQUALS((int)GTEXIT_WAITING_FOR_TIME_STEP, (int)crosses.m_reason);
  TS_ASSERT_DELTA(12.0, crosses.m_times.back(), 1e-9);
  double furthest = 0.0;
  for (const Pt3d& pt : crosses.m_trace)
    furthest = std::max(furthest, pt.x);
  // Out to about 8.5 by the slack and back to about 5.5 by the end of the window. Euler with
  // the default 1.2 growth factor is coarse in a field that varies in time, so only the shape
  // is asserted: it went well out and came well back.
  TS_ASSERT(furthest > 8.0);
  TS_ASSERT(crosses.m_trace.back().x < furthest - 1.0);

  SeriesTrace stops = iTraceSeries(reversal, 2, 12.0, {5.5, 5.5, 0});
  TS_ASSERT_EQUALS((int)GTEXIT_MIN_DELTA_TIME, (int)stops.m_reason);
  TS_ASSERT(stops.m_times.back() < 6.0);
} // XmGridTraceUnitTests::testReversalBetweenStepsDependsOnMinDeltaTime
//------------------------------------------------------------------------------
/// \brief Verifies an inactive point's placeholder does not set the field's speed scale.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testPeakSpeedIgnoresInactivePoints()
{
  iCheckPlaceholderSetsNoPeak(DataLocationEnum::LOC_POINTS, Pt3d(1e6, 0.0, 0.0), false);
} // XmGridTraceUnitTests::testPeakSpeedIgnoresInactivePoints
//------------------------------------------------------------------------------
/// \brief Verifies an inactive cell's placeholder does not set the field's speed scale.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testPeakSpeedIgnoresInactiveCells()
{
  iCheckPlaceholderSetsNoPeak(DataLocationEnum::LOC_CELLS, Pt3d(1e6, 0.0, 0.0), false);
} // XmGridTraceUnitTests::testPeakSpeedIgnoresInactiveCells
//------------------------------------------------------------------------------
/// \brief Verifies no-data and infinite vectors do not set the field's speed scale.
///
/// They are at active locations here, so only their values say that they are not speeds.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testPeakSpeedIgnoresVectorsThatAreNotSpeeds()
{
  const double infinity = std::numeric_limits<double>::infinity();
  for (const DataLocationEnum loc : {DataLocationEnum::LOC_POINTS, DataLocationEnum::LOC_CELLS})
  {
    iCheckPlaceholderSetsNoPeak(loc, Pt3d(XM_NODATA, 0.0, 0.0), true);
    iCheckPlaceholderSetsNoPeak(loc, Pt3d(0.0, XM_NODATA, 0.0), true);
    iCheckPlaceholderSetsNoPeak(loc, Pt3d(infinity, 0.0, 0.0), true);
  }
} // XmGridTraceUnitTests::testPeakSpeedIgnoresVectorsThatAreNotSpeeds
//------------------------------------------------------------------------------
/// \brief Verifies a point that is in no cell does not set the field's speed scale either.
///
/// Nothing is inactive here, so only the grid says that the vector at the loose point can never
/// be interpolated. Counted, it would stop the seed at its first step, as in
/// iCheckPlaceholderSetsNoPeak.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testPeakSpeedIgnoresPointsInNoCell()
{
  const VecPt3d points = {{0, 0, 0}, {40, 0, 0}, {40, 40, 0}, {0, 40, 0}, {60, 60, 0}};
  BSHP<XmGridTrace> tracer = XmGridTrace::New(XmUGrid::New(points, {XMU_QUAD, 4, 0, 1, 2, 3}));
  tracer->SetMaxChangeDistance(0.5);
  VecPt3d vectors(points.size(), Pt3d(1e-5, 0.0, 0.0));
  vectors.back() = Pt3d(1e6, 0.0, 0.0);
  for (const double time : {0.0, 1e4})
  {
    tracer->AddGridScalarsAtTime(vectors, DataLocationEnum::LOC_POINTS, DynBitset(),
                                 DataLocationEnum::LOC_POINTS, time);
  }

  VecPt3d trace;
  VecDbl times;
  tracer->TracePoint({0.5, 5.5, 0.0}, 0.0, trace, times);
  TS_ASSERT_EQUALS((int)GTEXIT_WAITING_FOR_TIME_STEP, (int)tracer->GetExitReason());
  TS_ASSERT_EQUALS(false, trace.empty());
  if (!trace.empty())
    TS_ASSERT_DELTA(0.6, trace.back().x, 1e-6);
} // XmGridTraceUnitTests::testPeakSpeedIgnoresPointsInNoCell
//------------------------------------------------------------------------------
/// \brief test that an activity bitset shorter than the grid is read within its bounds
///
/// AddGridScalarsAtTime refuses one that is too short before iCellActivity sees it, so nothing
/// reaching iCellActivity through the public API can exercise its bounds tests. This calls it
/// directly, the way testDotProduct calls
/// iGetDirAsCosTheta, and pins what the missing entries are taken to mean.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testCellActivityStaysInsideAShortBitset()
{
  std::shared_ptr<XmUGrid> ugrid = iCreateTwoTriangleUGrid();

  // Empty activity is every cell active, whatever location it claims to be in.
  const std::vector<char> none = iCellActivity(*ugrid, DynBitset(), DataLocationEnum::LOC_CELLS);
  TS_ASSERT_EQUALS(2, (int)none.size());
  TS_ASSERT_EQUALS(1, (int)none[0]);
  TS_ASSERT_EQUALS(1, (int)none[1]);

  // One flag for two cells. Cell 0 is read from it; cell 1 is past the end and reads as
  // inactive. This pins what the missing flag means rather than the guard itself: the bitset
  // keeps its storage block zeroed past its size, so dropping the bounds test would read a
  // false there and give the same answer. The point case below is the one that fails without
  // its guard.
  DynBitset shortCells(1);
  shortCells[0] = true;
  const std::vector<char> byCell = iCellActivity(*ugrid, shortCells, DataLocationEnum::LOC_CELLS);
  TS_ASSERT_EQUALS(2, (int)byCell.size());
  TS_ASSERT_EQUALS(1, (int)byCell[0]);
  TS_ASSERT_EQUALS(0, (int)byCell[1]);

  // Two flags for four points. Point 1 is inactive and belongs to cell 0 alone, so cell 0
  // switches off; points 2 and 3 are past the end and leave cell 1 active.
  DynBitset shortPoints(2);
  shortPoints[0] = true;
  shortPoints[1] = false;
  const std::vector<char> byPoint =
    iCellActivity(*ugrid, shortPoints, DataLocationEnum::LOC_POINTS);
  TS_ASSERT_EQUALS(2, (int)byPoint.size());
  TS_ASSERT_EQUALS(0, (int)byPoint[0]);
  TS_ASSERT_EQUALS(1, (int)byPoint[1]);
} // XmGridTraceUnitTests::testCellActivityStaysInsideAShortBitset
//------------------------------------------------------------------------------
/// \brief Verifies a seed released exactly at the end of the window derives its first step
///        once the next time step arrives.
///
/// This is the one way a started trace resumes with no step size: the seed is evaluated and
/// recorded, but no time is left in the window to step through, so it waits with the zero it
/// began with. The resumed call has to derive a step then. Stepping with the zero instead
/// would move nothing and trip none of the loop's exits, and the call would never return.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testSeedReleasedAtWindowEndDerivesItsFirstStep()
{
  BenchmarkGrid grid = iBuildBenchmarkGrid(11, 11.0);
  BSHP<XmGridTrace> tracer = XmGridTrace::New(grid.m_ugrid);
  tracer->SetMaxChangeDistance(0.5);
  const DynBitset allActive;
  const VecPt3d vectors(grid.m_points.size(), Pt3d(0.1, 0.0, 0.0));
  tracer->AddGridScalarsAtTime(vectors, DataLocationEnum::LOC_POINTS, allActive,
                               DataLocationEnum::LOC_POINTS, 0.0);
  tracer->AddGridScalarsAtTime(vectors, DataLocationEnum::LOC_POINTS, allActive,
                               DataLocationEnum::LOC_POINTS, 1.0);

  tracer->StartTraces({{0.5, 5.5, 0.0}}, {1.0});
  tracer->ContinueTraces();
  std::vector<VecPt3d> traces;
  std::vector<VecDbl> times;
  std::vector<XmGridTraceExitEnum> reasons;
  tracer->GetTraceResults(traces, times, reasons);
  TS_ASSERT_EQUALS((int)GTEXIT_WAITING_FOR_TIME_STEP, (int)reasons[0]);
  TS_ASSERT_EQUALS(size_t(1), traces[0].size());

  tracer->AddGridScalarsAtTime(vectors, DataLocationEnum::LOC_POINTS, allActive,
                               DataLocationEnum::LOC_POINTS, 11.0);
  tracer->ContinueTraces();
  tracer->GetTraceResults(traces, times, reasons);
  TS_ASSERT_EQUALS((int)GTEXIT_WAITING_FOR_TIME_STEP, (int)reasons[0]);
  // 1e-6 rather than tighter: the field is held as float, and the distance cap counts the still
  // speed beside the particle's own, which shortens each step by a few parts in 1e9 and leaves a
  // sliver of window too short a move to record.
  TS_ASSERT_DELTA(11.0, times[0].back(), 1e-6);
  TS_ASSERT_DELTA(1.5, traces[0].back().x, 1e-6);
  // The first step is the max change distance over the seed's speed, five time units. A fixed
  // first step of 1.0 would have reached only 0.6 by time 2, and the cap would not have
  // lengthened it.
  TS_ASSERT(traces[0].size() >= 3);
  if (traces[0].size() >= 3)
  {
    TS_ASSERT_DELTA(6.0, times[0][1], 1e-6);
    TS_ASSERT_DELTA(1.0, traces[0][1].x, 1e-6);
  }
} // XmGridTraceUnitTests::testSeedReleasedAtWindowEndDerivesItsFirstStep
//------------------------------------------------------------------------------
/// \brief Where each path of a traced batch starts, or XM_NODATA for an empty path.
/// \param[in] a_traces The paths, as GetTraceResults returns them
/// \return The first position of each path, in batch order
//------------------------------------------------------------------------------
VecPt3d iFirstPoints(const std::vector<VecPt3d>& a_traces)
{
  VecPt3d starts;
  for (const VecPt3d& trace : a_traces)
    starts.push_back(trace.empty() ? Pt3d(XM_NODATA, XM_NODATA, XM_NODATA) : trace.front());
  return starts;
} // iFirstPoints
//------------------------------------------------------------------------------
/// \brief Returns a tracer over two trapezoids and an empty cell, with a point field in +x.
///
///  3---------2-------------5
///  |          \            |
///  |    0      \     2     |
///  |            \          |
///  0-------------1---------4
///
/// Neither trapezoid's point mean is its area centroid, so which of the two a cell seed
/// starts at can be told apart. Cell 1 is empty: it has no points at all. It is not last
/// because xmsgrid (9.1.1) loses every point's adjacent cells when the stream ends in one.
/// \return the tracer, with steps at 0 and 10 loaded
//------------------------------------------------------------------------------
BSHP<XmGridTrace> iCreateTrapezoidTracer()
{
  VecPt3d points = {{0, 0, 0}, {4, 0, 0}, {3, 2, 0}, {0, 2, 0}, {6, 0, 0}, {6, 2, 0}};
  VecInt cells = {XMU_QUAD, 4, 0, 1, 2, 3, XMU_EMPTY_CELL, 0, XMU_QUAD, 4, 1, 4, 5, 2};
  BSHP<XmGridTrace> tracer = XmGridTrace::New(XmUGrid::New(points, cells));
  tracer->SetMaxChangeDistance(0.5);
  const DynBitset allActive;
  const VecPt3d vectors(points.size(), Pt3d(0.1, 0.0, 0.0));
  tracer->AddGridScalarsAtTime(vectors, DataLocationEnum::LOC_POINTS, allActive,
                               DataLocationEnum::LOC_POINTS, 0.0);
  tracer->AddGridScalarsAtTime(vectors, DataLocationEnum::LOC_POINTS, allActive,
                               DataLocationEnum::LOC_POINTS, 10.0);
  return tracer;
} // iCreateTrapezoidTracer
//------------------------------------------------------------------------------
/// \brief An indexed batch of points starts each path at its point, in the order the indices
///        were given.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testIndexSeedsStartAtPoints()
{
  BSHP<XmGridTrace> tracer = iCreateTrapezoidTracer();
  std::vector<VecPt3d> traces;
  std::vector<VecDbl> times;
  std::vector<XmGridTraceExitEnum> reasons;

  // Out of order on purpose: a caller pairs each path with its index by position alone.
  TS_ASSERT(tracer->StartTracesAtIndices({3, 0}, DataLocationEnum::LOC_POINTS, {0.0, 0.0}));
  tracer->ContinueTraces();
  tracer->GetTraceResults(traces, times, reasons);
  const VecPt3d expectedPointStarts = {{0, 2, 0}, {0, 0, 0}};
  TS_ASSERT_DELTA_VECPT3D(expectedPointStarts, iFirstPoints(traces), 1e-12);
} // XmGridTraceUnitTests::testIndexSeedsStartAtPoints
//------------------------------------------------------------------------------
/// \brief An indexed batch of cells starts each path at the mean of its cell's points, in
///        the order the indices were given, and an empty cell keeps its slot.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testIndexSeedsStartAtCellMeans()
{
  BSHP<XmGridTrace> tracer = iCreateTrapezoidTracer();
  std::vector<VecPt3d> traces;
  std::vector<VecDbl> times;
  std::vector<XmGridTraceExitEnum> reasons;

  // The point means are (4.75, 1) and (1.75, 1). The area centroids are (4.73, 1.07) and
  // (1.76, 0.95), pulled toward each trapezoid's wider side; the mean is what a display
  // drawing one glyph per cell puts the glyph at. The empty cell has neither, and keeps its
  // slot with an empty path.
  TS_ASSERT(tracer->StartTracesAtIndices({2, 0, 1}, DataLocationEnum::LOC_CELLS, {0.0, 0.0, 0.0}));
  tracer->ContinueTraces();
  tracer->GetTraceResults(traces, times, reasons);
  const Pt3d noPath(XM_NODATA, XM_NODATA, XM_NODATA);
  const VecPt3d expectedCellStarts = {{4.75, 1, 0}, {1.75, 1, 0}, noPath};
  TS_ASSERT_DELTA_VECPT3D(expectedCellStarts, iFirstPoints(traces), 1e-12);
  TS_ASSERT_EQUALS((int)GTEXIT_SEED_NOT_TRACEABLE, (int)reasons[2]);

  VecDbl magnitudes;
  tracer->GetSeedMagnitudes(magnitudes);
  const VecDbl expectedMagnitudes = {0.1, 0.1, XM_NODATA};
  TS_ASSERT_DELTA_VEC(expectedMagnitudes, magnitudes, 1e-6);
} // XmGridTraceUnitTests::testIndexSeedsStartAtCellMeans
//------------------------------------------------------------------------------
/// \brief An indexed batch that cannot be seeded as given is refused whole.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testIndexSeedsRefuseABadBatch()
{
  BSHP<XmGridTrace> tracer = iCreateTrapezoidTracer();
  std::vector<VecPt3d> traces;
  std::vector<VecDbl> times;
  std::vector<XmGridTraceExitEnum> reasons;
  // Starts a good batch first, so each case also shows that a refusal discards the batch
  // before it, as a refused StartTraces does: a caller that missed the false would otherwise
  // read the previous batch's paths as this one's.
  auto refused = [&](const VecInt& a_indices, DataLocationEnum a_loc, const VecDbl& a_times) {
    TS_ASSERT(tracer->StartTracesAtIndices({0}, DataLocationEnum::LOC_POINTS, {0.0}));
    tracer->GetTraceResults(traces, times, reasons);
    TS_ASSERT_EQUALS(size_t(1), traces.size());
    const bool accepted = tracer->StartTracesAtIndices(a_indices, a_loc, a_times);
    tracer->GetTraceResults(traces, times, reasons);
    return !accepted && traces.empty();
  };

  TS_ASSERT(refused({0}, DataLocationEnum::LOC_UNKNOWN, {0.0}));
  TS_ASSERT(refused({0, 1}, DataLocationEnum::LOC_POINTS, {0.0}));
  // Six points and three cells, so the first index past each end.
  TS_ASSERT(refused({0, 6}, DataLocationEnum::LOC_POINTS, {0.0, 0.0}));
  TS_ASSERT(refused({3}, DataLocationEnum::LOC_CELLS, {0.0}));
  TS_ASSERT(refused({-1}, DataLocationEnum::LOC_CELLS, {0.0}));

  // Nothing to seed is not a mistake: a caller whose selection came up empty gets an empty
  // batch, not an error.
  TS_ASSERT(tracer->StartTracesAtIndices({}, DataLocationEnum::LOC_CELLS, {}));
} // XmGridTraceUnitTests::testIndexSeedsRefuseABadBatch
//------------------------------------------------------------------------------
/// \brief Returns a tracer over a concave quad and the triangle filling its notch.
///
/// Cell 0 is the arrowhead 0-3-2-1, pointing +x from the y axis with its notch at point 1;
/// cell 1 is the triangle 0-1-2 filling the notch.
///
///   point 0 (0, 0)   point 1 (3, 2)   point 2 (0, 4)   point 3 (4, 2)
///
/// Cell 0's point mean, (1.75, 2), is in the notch -- inside cell 1, not cell 0. The field
/// is point-located, uniform, in +y.
/// \param[in] a_activity1 The activity of the step at time 0
/// \param[in] a_activity2 The activity of the step at time 10
/// \param[in] a_activityLoc Whether the activity is per point or per cell
/// \return the tracer
//------------------------------------------------------------------------------
BSHP<XmGridTrace> iCreateNotchedTracer(const DynBitset& a_activity1,
                                       const DynBitset& a_activity2,
                                       DataLocationEnum a_activityLoc)
{
  VecPt3d points = {{0, 0, 0}, {3, 2, 0}, {0, 4, 0}, {4, 2, 0}};
  VecInt cells = {XMU_QUAD, 4, 0, 3, 2, 1, XMU_TRIANGLE, 3, 0, 1, 2};
  BSHP<XmGridTrace> tracer = XmGridTrace::New(XmUGrid::New(points, cells));
  tracer->SetMaxChangeDistance(0.5);
  const VecPt3d vectors(points.size(), Pt3d(0.0, 0.1, 0.0));
  tracer->AddGridScalarsAtTime(vectors, DataLocationEnum::LOC_POINTS, a_activity1, a_activityLoc,
                               0.0);
  tracer->AddGridScalarsAtTime(vectors, DataLocationEnum::LOC_POINTS, a_activity2, a_activityLoc,
                               10.0);
  return tracer;
} // iCreateNotchedTracer
//------------------------------------------------------------------------------
/// \brief Which paths of a batch came back as untraceable seeds.
/// \param[in] a_tracer The tracer, with its batch already started
/// \return 1 for each path that is empty with GTEXIT_SEED_NOT_TRACEABLE, 0 for the rest
//------------------------------------------------------------------------------
VecInt iUntraceableSeeds(XmGridTrace& a_tracer)
{
  a_tracer.ContinueTraces();
  std::vector<VecPt3d> traces;
  std::vector<VecDbl> times;
  std::vector<XmGridTraceExitEnum> reasons;
  a_tracer.GetTraceResults(traces, times, reasons);
  VecInt untraceable;
  for (size_t i = 0; i < traces.size(); ++i)
    untraceable.push_back(traces[i].empty() && reasons[i] == GTEXIT_SEED_NOT_TRACEABLE);
  return untraceable;
} // iUntraceableSeeds
//------------------------------------------------------------------------------
/// \brief An indexed seed traces only if its point or cell is active at both loaded steps.
///
/// A point is active if any cell around it is; a cell, if it is itself, and a cell is
/// active only if all of its points are. The notched grid is what shows this is decided by
/// the index and not by where the seed lands: cell 0's seed lands in cell 1, which is active
/// throughout, so a seed placed there by position traces while cell 0's does not.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testIndexSeedActivityIsJudgedByIndex()
{
  const VecInt expected = {1, 0};

  // Cell 0 inactive at both steps. Point 3 is only in cell 0; point 1 is in both.
  DynBitset cellActivity;
  cellActivity.push_back(false);
  cellActivity.push_back(true);
  BSHP<XmGridTrace> tracer =
    iCreateNotchedTracer(cellActivity, cellActivity, DataLocationEnum::LOC_CELLS);
  tracer->StartTracesAtIndices({0, 1}, DataLocationEnum::LOC_CELLS, {0.0, 0.0});
  TS_ASSERT_EQUALS_VEC(expected, iUntraceableSeeds(*tracer));
  tracer->StartTracesAtIndices({3, 1}, DataLocationEnum::LOC_POINTS, {0.0, 0.0});
  TS_ASSERT_EQUALS_VEC(expected, iUntraceableSeeds(*tracer));
  tracer->StartTraces({{1.75, 2, 0}}, {0.0});
  TS_ASSERT_EQUALS_VEC(VecInt{0}, iUntraceableSeeds(*tracer));

  // Cell 0 inactive at only one of the two steps, either one, which is as good as inactive:
  // the seed's field is blended from both.
  DynBitset allCellsActive;
  allCellsActive.push_back(true);
  allCellsActive.push_back(true);
  tracer = iCreateNotchedTracer(allCellsActive, cellActivity, DataLocationEnum::LOC_CELLS);
  tracer->StartTracesAtIndices({0, 1}, DataLocationEnum::LOC_CELLS, {0.0, 0.0});
  TS_ASSERT_EQUALS_VEC(expected, iUntraceableSeeds(*tracer));
  tracer->StartTracesAtIndices({3, 1}, DataLocationEnum::LOC_POINTS, {0.0, 0.0});
  TS_ASSERT_EQUALS_VEC(expected, iUntraceableSeeds(*tracer));
  tracer = iCreateNotchedTracer(cellActivity, allCellsActive, DataLocationEnum::LOC_CELLS);
  tracer->StartTracesAtIndices({0, 1}, DataLocationEnum::LOC_CELLS, {0.0, 0.0});
  TS_ASSERT_EQUALS_VEC(expected, iUntraceableSeeds(*tracer));

  // Point 3 inactive, which makes cell 0 inactive and leaves cell 1 alone.
  DynBitset pointActivity;
  for (bool active : {true, true, true, false})
    pointActivity.push_back(active);
  tracer = iCreateNotchedTracer(pointActivity, pointActivity, DataLocationEnum::LOC_POINTS);
  tracer->StartTracesAtIndices({0, 1}, DataLocationEnum::LOC_CELLS, {0.0, 0.0});
  TS_ASSERT_EQUALS_VEC(expected, iUntraceableSeeds(*tracer));
  tracer->StartTracesAtIndices({3, 1}, DataLocationEnum::LOC_POINTS, {0.0, 0.0});
  TS_ASSERT_EQUALS_VEC(expected, iUntraceableSeeds(*tracer));
} // XmGridTraceUnitTests::testIndexSeedActivityIsJudgedByIndex
//------------------------------------------------------------------------------
/// \brief An indexed seed is judged by the two steps loaded now, not by a step since dropped.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testIndexSeedActivityFollowsTheLoadedSteps()
{
  // Cell 0 inactive at time 0 only, so once a third step drops it, cell 0 is active at both
  // steps left and its seeds are no longer refused.
  DynBitset cellActivity;
  cellActivity.push_back(false);
  cellActivity.push_back(true);
  DynBitset allCellsActive;
  allCellsActive.push_back(true);
  allCellsActive.push_back(true);
  BSHP<XmGridTrace> tracer =
    iCreateNotchedTracer(cellActivity, allCellsActive, DataLocationEnum::LOC_CELLS);
  const VecPt3d vectors(4, Pt3d(0.0, 0.1, 0.0));
  tracer->AddGridScalarsAtTime(vectors, DataLocationEnum::LOC_POINTS, allCellsActive,
                               DataLocationEnum::LOC_CELLS, 20.0);

  const VecInt expected = {0, 0};
  tracer->StartTracesAtIndices({0, 1}, DataLocationEnum::LOC_CELLS, {10.0, 10.0});
  TS_ASSERT_EQUALS_VEC(expected, iUntraceableSeeds(*tracer));
  tracer->StartTracesAtIndices({3, 1}, DataLocationEnum::LOC_POINTS, {10.0, 10.0});
  TS_ASSERT_EQUALS_VEC(expected, iUntraceableSeeds(*tracer));
} // XmGridTraceUnitTests::testIndexSeedActivityFollowsTheLoadedSteps
//------------------------------------------------------------------------------
/// \brief The points of a 10 x 10 quad with one corner raised; see iCreateRaisedCornerTracer.
/// \return the points, counterclockwise from the origin
//------------------------------------------------------------------------------
VecPt3d iRaisedCornerPoints()
{
  const VecPt3d points = {{0, 0, 0}, {10, 0, 0}, {10, 10, 10}, {0, 10, 0}};
  return points;
} // iRaisedCornerPoints
//------------------------------------------------------------------------------
/// \brief Returns a tracer over a 10 x 10 quad with one corner raised, and a uniform field.
///
///  3 (0, 10, 0)     2 (10, 10, 10)
///
///  0 (0, 0, 0)      1 (10, 0, 0)
///
/// Its centroid fan -- what a display draws the grid with, and how cell-located data is
/// triangulated -- puts the centroid at (5, 5) with the mean corner z, 2.5. Ear cutting, how
/// point-located data is triangulated, splits it along a diagonal instead, putting 0 or 5
/// there, so which of the two a z came from shows. The field runs toward point 0, across
/// several of the fan's triangles.
/// \param[in] a_scalarLoc1 Whether the field at time 0 is per point or per cell
/// \param[in] a_scalarLoc2 Likewise for the field at time 100
/// \param[in] a_vector The field's vector, the same everywhere and at both steps
/// \return the tracer, with steps at 0 and 100 loaded
//------------------------------------------------------------------------------
BSHP<XmGridTrace> iCreateRaisedCornerTracer(DataLocationEnum a_scalarLoc1,
                                            DataLocationEnum a_scalarLoc2,
                                            const Pt3d& a_vector = Pt3d(-1.0, -0.5, 0.0))
{
  const VecPt3d points = iRaisedCornerPoints();
  BSHP<XmGridTrace> tracer = XmGridTrace::New(XmUGrid::New(points, {XMU_QUAD, 4, 0, 1, 2, 3}));
  tracer->SetMaxChangeDistance(1.0);
  const DynBitset allActive;
  double time = 0.0;
  for (DataLocationEnum loc : {a_scalarLoc1, a_scalarLoc2})
  {
    const size_t count = loc == DataLocationEnum::LOC_POINTS ? points.size() : 1;
    tracer->AddGridScalarsAtTime(VecPt3d(count, a_vector), loc, allActive, loc, time);
    time += 100.0;
  }
  return tracer;
} // iCreateRaisedCornerTracer
//------------------------------------------------------------------------------
/// \brief Gives each point of a path past the raised-corner quad the z of the one before it.
///
/// A trace that crosses the quad's boundary coasts on at the crossing's z, there being no
/// surface out there, so the surface functions below leave such points to this.
/// \param[in] a_trace A path whose points inside the quad already have their z
/// \return a_trace with every point outside the quad at the z of the point before it
//------------------------------------------------------------------------------
VecPt3d iHoldZPastRaisedCornerQuad(VecPt3d a_trace)
{
  const double tol = 1e-9;
  for (size_t i = 1; i < a_trace.size(); ++i)
  {
    const Pt3d& pt = a_trace[i];
    if (pt.x < -tol || pt.y < -tol || pt.x > 10 + tol || pt.y > 10 + tol)
      a_trace[i].z = a_trace[i - 1].z;
  }
  return a_trace;
} // iHoldZPastRaisedCornerQuad
//------------------------------------------------------------------------------
/// \brief A path with each z replaced by the raised-corner quad's centroid-fan surface.
///
/// In each fan triangle the centroid's weight is the distance to the nearest edge over the
/// centroid's own, 5, and only the two triangles meeting at the raised corner give that
/// corner any weight: (x + y - 10) / 10 of it.
/// \param[in] a_trace Positions in the quad, or past it once the path has left
/// \return a_trace with every z on the surface, or held past it
//------------------------------------------------------------------------------
VecPt3d iOnRaisedCornerFan(VecPt3d a_trace)
{
  for (Pt3d& pt : a_trace)
  {
    const double toEdge = std::min({pt.x, pt.y, 10 - pt.x, 10 - pt.y});
    pt.z = 2.5 * toEdge / 5 + 10 * std::max(0.0, (pt.x + pt.y - 10) / 10);
  }
  return iHoldZPastRaisedCornerQuad(a_trace);
} // iOnRaisedCornerFan
//------------------------------------------------------------------------------
/// \brief A path with each z replaced by the raised-corner quad's point elevations,
///        interpolated as point-located data is.
///
/// The elevations go through xmsextractor as point scalars, which ear cuts the quad as it does
/// a point-located field, so this does not depend on which diagonal it cuts along. They are
/// floats there, so compare to about 1e-5.
/// \param[in] a_trace Positions in the quad, or past it once the path has left
/// \return a_trace with every z from the points, or held past the quad
//------------------------------------------------------------------------------
VecPt3d iFromRaisedCornerPoints(VecPt3d a_trace)
{
  const VecPt3d points = iRaisedCornerPoints();
  BSHP<XmUGrid2dDataExtractor> elevations =
    XmUGrid2dDataExtractor::New(XmUGrid::New(points, {XMU_QUAD, 4, 0, 1, 2, 3}));
  VecFlt pointZ;
  for (const Pt3d& point : points)
    pointZ.push_back((float)point.z);
  elevations->SetGridPointScalars(pointZ, DynBitset(), DataLocationEnum::LOC_POINTS);
  for (Pt3d& pt : a_trace)
    pt.z = elevations->ExtractAtLocation(pt);
  return iHoldZPastRaisedCornerQuad(a_trace);
} // iFromRaisedCornerPoints
//------------------------------------------------------------------------------
/// \brief Each field location with the z it gives a path on the raised-corner quad.
/// \return the locations, each with the function that puts a path's z where it should be
//------------------------------------------------------------------------------
std::vector<std::pair<DataLocationEnum, VecPt3d (*)(VecPt3d)>> iRaisedCornerSurfaces()
{
  return {{DataLocationEnum::LOC_POINTS, iFromRaisedCornerPoints},
          {DataLocationEnum::LOC_CELLS, iOnRaisedCornerFan}};
} // iRaisedCornerSurfaces
//------------------------------------------------------------------------------
/// \brief Traces the raised-corner quad from each kind of seed.
///
/// A position given a z nowhere near the surface, 99; the cell, from its point mean (5, 5);
/// the raised corner; and TracePoint from the same position.
/// \param[in] a_tracer The tracer, from iCreateRaisedCornerTracer
/// \return the path of each, in that order
//------------------------------------------------------------------------------
std::vector<VecPt3d> iTraceEachKindOfSeed(XmGridTrace& a_tracer)
{
  std::vector<VecPt3d> paths;
  std::vector<VecPt3d> traces;
  std::vector<VecDbl> times;
  std::vector<XmGridTraceExitEnum> reasons;
  auto tracedPath = [&]() {
    a_tracer.ContinueTraces();
    a_tracer.GetTraceResults(traces, times, reasons);
    TS_ASSERT_EQUALS(size_t(1), traces.size());
    return traces.empty() ? VecPt3d() : traces[0];
  };
  const Pt3d offSurfaceSeed(8, 3, 99);
  a_tracer.StartTraces({offSurfaceSeed}, {0.0});
  paths.push_back(tracedPath());
  TS_ASSERT(a_tracer.StartTracesAtIndices({0}, DataLocationEnum::LOC_CELLS, {0.0}));
  paths.push_back(tracedPath());
  TS_ASSERT(a_tracer.StartTracesAtIndices({2}, DataLocationEnum::LOC_POINTS, {0.0}));
  paths.push_back(tracedPath());
  VecPt3d single;
  VecDbl singleTimes;
  a_tracer.TracePoint(offSurfaceSeed, 0.0, single, singleTimes);
  paths.push_back(single);
  return paths;
} // iTraceEachKindOfSeed
//------------------------------------------------------------------------------
/// \brief Every position traced through a cell-located field lies on the centroid fan a
///        display draws the grid with, however it was seeded.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testCellFieldPathsLieOnTheCentroidFan()
{
  BSHP<XmGridTrace> tracer =
    iCreateRaisedCornerTracer(DataLocationEnum::LOC_CELLS, DataLocationEnum::LOC_CELLS);
  const std::vector<VecPt3d> paths = iTraceEachKindOfSeed(*tracer);

  // The cell's seed is the fan's centroid, where ear cutting would give 0 or 5.
  TS_ASSERT_DELTA(2.5, iFirstPoints(paths)[1].z, 1e-9);
  TS_ASSERT_DELTA(10.0, iFirstPoints(paths)[2].z, 1e-9);
  for (const VecPt3d& path : paths)
  {
    // Several steps each. All but the cell seed's cross from one fan triangle into another;
    // that one stays in the left triangle, where ear cutting would still put z at x or 0.
    TS_ASSERT(path.size() >= 5);
    TS_ASSERT_DELTA_VECPT3D(iOnRaisedCornerFan(path), path, 1e-6);
  }
} // XmGridTraceUnitTests::testCellFieldPathsLieOnTheCentroidFan
//------------------------------------------------------------------------------
/// \brief Every position traced through a point-located field takes its z from the grid's
///        points, interpolated in the triangle the field is, however it was seeded.
///
/// Not from the centroid fan: the cell's seed at (5, 5) gets 0 or 5, by the diagonal the quad
/// is cut along, rather than the fan's 2.5.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testPointFieldPathsTakeZFromThePoints()
{
  BSHP<XmGridTrace> tracer =
    iCreateRaisedCornerTracer(DataLocationEnum::LOC_POINTS, DataLocationEnum::LOC_POINTS);
  const std::vector<VecPt3d> paths = iTraceEachKindOfSeed(*tracer);

  TS_ASSERT_DELTA(10.0, iFirstPoints(paths)[2].z, 1e-9);
  for (const VecPt3d& path : paths)
  {
    TS_ASSERT(path.size() >= 5);
    TS_ASSERT_DELTA_VECPT3D(iFromRaisedCornerPoints(path), path, 1e-5);
  }
} // XmGridTraceUnitTests::testPointFieldPathsTakeZFromThePoints
//------------------------------------------------------------------------------
/// \brief A path cut short by the max tracing distance ends on the surface too.
///
/// The end point falls part way along a step, where the field was never looked up, so its z
/// takes a search of the field's triangulation. With cell data the step from (8, 3) crosses a
/// fan edge: interpolating z between the step's two ends would put it at 0.95 rather than the
/// fan's 0.83.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testMaxDistanceEndLiesOnTheSurface()
{
  for (const auto& [loc, onSurface] : iRaisedCornerSurfaces())
  {
    BSHP<XmGridTrace> tracer = iCreateRaisedCornerTracer(loc, loc);
    tracer->SetMaxChangeDistance(4.0);
    tracer->SetMaxTracingDistance(3.0);
    tracer->StartTraces({{8, 3, 0}}, {0.0});
    tracer->ContinueTraces();
    std::vector<VecPt3d> traces;
    std::vector<VecDbl> times;
    std::vector<XmGridTraceExitEnum> reasons;
    tracer->GetTraceResults(traces, times, reasons);

    TS_ASSERT_EQUALS((int)GTEXIT_MAX_TRACING_DISTANCE, (int)reasons[0]);
    // Three units along (-2, -1) / sqrt(5) from the seed
    const Pt3d end(8 - 6 / sqrt(5.0), 3 - 3 / sqrt(5.0), 0);
    TS_ASSERT_DELTA_VECPT3D(onSurface({{8, 3, 0}, end}), traces[0], 1e-5);
  }
} // XmGridTraceUnitTests::testMaxDistanceEndLiesOnTheSurface
//------------------------------------------------------------------------------
/// \brief A path takes the first time step's z when its two steps are triangulated
///        differently.
///
/// Cell data at one step and point data at the other cannot share a triangulation, so each
/// lookup finds two places, one in each, with a z of its own. Cells first put the path on the
/// centroid fan; points first take z from the points.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testSurfaceZWhenStepsDoNotShareATriangulation()
{
  const std::tuple<DataLocationEnum, DataLocationEnum, VecPt3d (*)(VecPt3d)> cases[] = {
    {DataLocationEnum::LOC_CELLS, DataLocationEnum::LOC_POINTS, iOnRaisedCornerFan},
    {DataLocationEnum::LOC_POINTS, DataLocationEnum::LOC_CELLS, iFromRaisedCornerPoints}};
  for (const auto& [first, second, onSurface] : cases)
  {
    BSHP<XmGridTrace> tracer = iCreateRaisedCornerTracer(first, second);
    VecPt3d trace;
    VecDbl times;
    tracer->TracePoint({8, 3, 0}, 0.0, trace, times);
    TS_ASSERT(trace.size() >= 5);
    TS_ASSERT_DELTA_VECPT3D(onSurface(trace), trace, 1e-5);
  }
} // XmGridTraceUnitTests::testSurfaceZWhenStepsDoNotShareATriangulation
//------------------------------------------------------------------------------
/// \brief A path that stops in still water ends on the surface.
///
/// The still stop records its last point separately from an ordinary step. At (8, 3) the fan
/// puts the surface at 2, and the points at 1 or 3 by the diagonal; the seed is given 0.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testStillEndLiesOnTheSurface()
{
  const Pt3d still(0.0, 0.0, 0.0);
  for (const auto& [loc, onSurface] : iRaisedCornerSurfaces())
  {
    BSHP<XmGridTrace> tracer = iCreateRaisedCornerTracer(loc, loc, still);
    VecPt3d trace;
    VecDbl times;
    tracer->TracePoint({8, 3, 0}, 0.0, trace, times);
    TS_ASSERT_EQUALS((int)GTEXIT_ZERO_VELOCITY, (int)tracer->GetExitReason());
    TS_ASSERT_DELTA_VECPT3D(onSurface({{8, 3, 0}, {8, 3, 0}}), trace, 1e-5);
  }
} // XmGridTraceUnitTests::testStillEndLiesOnTheSurface
//------------------------------------------------------------------------------
/// \brief A path that leaves the grid crosses the boundary on the surface, and coasts on
///        past it at the crossing's z.
///
/// The crossing is looked up separately from an ordinary step. The field runs from (8, 3) out
/// across edge 1-2 at (10, 4), where the surface is 4; every other edge is at 0, which a z
/// never written would show as well. Past the edge there is no surface, so the coast to the
/// end of the window, 98 time units at (1, 0.5), stays at 4.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testLeftGridCoastsAtTheCrossingZ()
{
  for (const auto& [loc, onSurface] : iRaisedCornerSurfaces())
  {
    BSHP<XmGridTrace> tracer = iCreateRaisedCornerTracer(loc, loc, Pt3d(1.0, 0.5, 0.0));
    VecPt3d trace;
    VecDbl times;
    tracer->TracePoint({8, 3, 0}, 0.0, trace, times);
    TS_ASSERT_EQUALS((int)GTEXIT_WAITING_FOR_TIME_STEP, (int)tracer->GetExitReason());
    TS_ASSERT_DELTA_VECPT3D(onSurface(trace), trace, 1e-5);
    const VecPt3d end = trace.size() < 2 ? VecPt3d() : VecPt3d(trace.end() - 2, trace.end());
    const VecPt3d expectedEnd = {{10, 4, 4}, {108, 53, 4}};
    TS_ASSERT_DELTA_VECPT3D(expectedEnd, end, 1e-5);
  }
} // XmGridTraceUnitTests::testLeftGridCoastsAtTheCrossingZ
//------------------------------------------------------------------------------
/// \brief Asserts a path's last point continues the step before it at the same velocity,
///        and at the same z.
///
/// Velocities are recovered from positions and times, which is how a caller would see them.
/// \param[in] a_trace The path, which must hold at least the step before the crossing, the
///            crossing and the coast
/// \param[in] a_times The times, parallel to a_trace
//------------------------------------------------------------------------------
void iAssertCoastsOnFromItsLastStep(const VecPt3d& a_trace, const VecDbl& a_times)
{
  const size_t n = a_trace.size();
  TS_ASSERT(n >= 3 && a_times.size() == n);
  if (n < 3 || a_times.size() != n)
    return;
  const Pt3d& before = a_trace[n - 3];
  const Pt3d& crossing = a_trace[n - 2];
  const Pt3d& end = a_trace[n - 1];
  const double stepTime = a_times[n - 2] - a_times[n - 3];
  const double coastTime = a_times[n - 1] - a_times[n - 2];
  TS_ASSERT(stepTime > 0 && coastTime > 0);
  if (stepTime <= 0 || coastTime <= 0)
    return;
  const Pt3d stepVelocity((crossing.x - before.x) / stepTime, (crossing.y - before.y) / stepTime);
  const Pt3d coastVelocity((end.x - crossing.x) / coastTime, (end.y - crossing.y) / coastTime);
  TS_ASSERT_DELTA(stepVelocity.x, coastVelocity.x, 1e-6);
  TS_ASSERT_DELTA(stepVelocity.y, coastVelocity.y, 1e-6);
  TS_ASSERT_DELTA(crossing.z, end.z, 1e-9);
} // iAssertCoastsOnFromItsLastStep
//------------------------------------------------------------------------------
/// \brief A trace that leaves the grid carries on in the direction it left in.
///
/// The field (1, x / 10) turns north as it runs east across a 10 x 10 quad, and is (1, 1) on
/// the east edge the trace leaves by. The coast continues the step that crossed -- taken at
/// the field a little inside the edge, so heading less north than (1, 1) -- rather than
/// turning to the field at the crossing, and spends what is left of the distance budget.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testLeavingTheGridContinuesItsLastStep()
{
  const VecPt3d points = {{0, 0, 0}, {10, 0, 0}, {10, 10, 0}, {0, 10, 0}};
  BSHP<XmGridTrace> tracer = XmGridTrace::New(XmUGrid::New(points, {XMU_QUAD, 4, 0, 1, 2, 3}));
  tracer->SetMaxChangeDistance(1.0);
  tracer->SetMaxTracingDistance(20.0);
  const VecPt3d field = {{1, 0, 0}, {1, 1, 0}, {1, 1, 0}, {1, 0, 0}};
  const DynBitset allActive;
  tracer->AddGridScalarsAtTime(field, DataLocationEnum::LOC_POINTS, allActive,
                               DataLocationEnum::LOC_POINTS, 0.0);
  tracer->AddGridScalarsAtTime(field, DataLocationEnum::LOC_POINTS, allActive,
                               DataLocationEnum::LOC_POINTS, 100.0);

  VecPt3d trace;
  VecDbl times;
  tracer->TracePoint({1, 1, 0}, 0.0, trace, times);

  TS_ASSERT_EQUALS((int)GTEXIT_MAX_TRACING_DISTANCE, (int)tracer->GetExitReason());
  TS_ASSERT(trace.size() >= 3);
  if (trace.size() < 3)
    return;
  const Pt3d& crossing = trace[trace.size() - 2];
  const Pt3d& end = trace.back();
  TS_ASSERT_DELTA(10.0, crossing.x, 1e-6);
  TS_ASSERT(end.x > 10.0);
  iAssertCoastsOnFromItsLastStep(trace, times);
  // Heading less north than the field at the crossing, which it would match had it turned.
  const double coastSlope = (end.y - crossing.y) / (end.x - crossing.x);
  TS_ASSERT(coastSlope < 0.99);
  double length = 0;
  for (size_t i = 1; i < trace.size(); ++i)
    length += Mdist(trace[i - 1].x, trace[i - 1].y, trace[i].x, trace[i].y);
  TS_ASSERT_DELTA(20.0, length, 1e-6);
} // XmGridTraceUnitTests::testLeavingTheGridContinuesItsLastStep
//------------------------------------------------------------------------------
/// \brief Coasts a trace out of the unit square and on through two windows, spending a budget
///        of 1.5 that runs out partway through the second.
///
/// It leaves heading east halfway through the first window and coasts to its end. Past the
/// grid the field no longer steers it, so the next window's field, due north, does not
/// either: it carries on east until the budget runs out.
/// \param[in] a_budget GTEXIT_MAX_TRACING_TIME or GTEXIT_MAX_TRACING_DISTANCE, which budget
///            to give it; at unit speed both run out at the same place and time
//------------------------------------------------------------------------------
void iAssertCoastsThroughTwoWindows(XmGridTraceExitEnum a_budget)
{
  BSHP<XmGridTrace> tracer;
  DynBitset activity;
  iCreateBareDefaultGrid(tracer, activity);
  if (a_budget == GTEXIT_MAX_TRACING_TIME)
    tracer->SetMaxTracingTime(1.5);
  else
    tracer->SetMaxTracingDistance(1.5);
  const VecPt3d east(4, Pt3d(1, 0, 0));
  const VecPt3d north(4, Pt3d(0, 1, 0));
  tracer->AddGridScalarsAtTime(east, DataLocationEnum::LOC_POINTS, activity,
                               DataLocationEnum::LOC_POINTS, 0.0);
  tracer->AddGridScalarsAtTime(east, DataLocationEnum::LOC_POINTS, activity,
                               DataLocationEnum::LOC_POINTS, 1.0);

  std::vector<VecPt3d> traces;
  std::vector<VecDbl> times;
  std::vector<XmGridTraceExitEnum> reasons;
  tracer->StartTraces({{.5, .5, 0}}, {0.0});
  TS_ASSERT_EQUALS(1, tracer->ContinueTraces());
  // Nothing new to coast through, so this adds nothing.
  TS_ASSERT_EQUALS(1, tracer->ContinueTraces());
  tracer->GetTraceResults(traces, times, reasons);
  const VecPt3d expectedWaiting = {{.5, .5, 0}, {1, .5, 0}, {1.5, .5, 0}};
  const VecDbl expectedWaitingTimes = {0, .5, 1};
  TS_ASSERT_EQUALS((int)GTEXIT_WAITING_FOR_TIME_STEP, (int)reasons[0]);
  TS_ASSERT_DELTA_VECPT3D(expectedWaiting, traces[0], 1e-9);
  TS_ASSERT_DELTA_VEC(expectedWaitingTimes, times[0], 1e-9);

  tracer->AddGridScalarsAtTime(north, DataLocationEnum::LOC_POINTS, activity,
                               DataLocationEnum::LOC_POINTS, 2.0);
  TS_ASSERT_EQUALS(0, tracer->ContinueTraces());
  tracer->GetTraceResults(traces, times, reasons);
  const VecPt3d expected = {{.5, .5, 0}, {1, .5, 0}, {1.5, .5, 0}, {2, .5, 0}};
  const VecDbl expectedTimes = {0, .5, 1, 1.5};
  TS_ASSERT_EQUALS((int)a_budget, (int)reasons[0]);
  TS_ASSERT_DELTA_VECPT3D(expected, traces[0], 1e-9);
  TS_ASSERT_DELTA_VEC(expectedTimes, times[0], 1e-9);
} // iAssertCoastsThroughTwoWindows
//------------------------------------------------------------------------------
/// \brief A coasting trace waits at the end of the window and resumes along the same line,
///        spending the time budget it has left.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testCoastingTraceWaitsForTheNextTimeStep()
{
  iAssertCoastsThroughTwoWindows(GTEXIT_MAX_TRACING_TIME);
} // XmGridTraceUnitTests::testCoastingTraceWaitsForTheNextTimeStep
//------------------------------------------------------------------------------
/// \brief A resumed coast spends the distance budget it has left, carried across windows.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testCoastingTraceSpendsItsDistanceAcrossTimeSteps()
{
  iAssertCoastsThroughTwoWindows(GTEXIT_MAX_TRACING_DISTANCE);
} // XmGridTraceUnitTests::testCoastingTraceSpendsItsDistanceAcrossTimeSteps
//------------------------------------------------------------------------------
/// \brief A seed on the boundary, heading out, coasts from where it is.
///
/// Its first step crosses no edge before leaving, so there is no crossing to find: the seed
/// is where the trace leaves. This used to end the trace holding only the seed.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testSeedOnTheBoundaryCoastsFromIt()
{
  BSHP<XmGridTrace> tracer;
  DynBitset activity;
  iCreateBareDefaultGrid(tracer, activity);
  const VecPt3d east(4, Pt3d(1, 0, 0));
  tracer->AddGridScalarsAtTime(east, DataLocationEnum::LOC_POINTS, activity,
                               DataLocationEnum::LOC_POINTS, 0.0);
  tracer->AddGridScalarsAtTime(east, DataLocationEnum::LOC_POINTS, activity,
                               DataLocationEnum::LOC_POINTS, 1.0);

  VecPt3d trace;
  VecDbl times;
  tracer->TracePoint({1, .5, 0}, 0.0, trace, times);

  const VecPt3d expected = {{1, .5, 0}, {2, .5, 0}};
  const VecDbl expectedTimes = {0, 1};
  TS_ASSERT_EQUALS((int)GTEXIT_WAITING_FOR_TIME_STEP, (int)tracer->GetExitReason());
  TS_ASSERT_DELTA_VECPT3D(expected, trace, 1e-9);
  TS_ASSERT_DELTA_VEC(expectedTimes, times, 1e-9);
} // XmGridTraceUnitTests::testSeedOnTheBoundaryCoastsFromIt
//------------------------------------------------------------------------------
/// \brief Returns a tracer over the unit square with a point field set by each point's x.
/// \param[in] a_west The vector at the two points on x = 0
/// \param[in] a_east The vector at the two points on x = 1
/// \return The tracer, with the field loaded at times 0 and 10
//------------------------------------------------------------------------------
BSHP<XmGridTrace> iUnitSquareWestToEast(const Pt3d& a_west, const Pt3d& a_east)
{
  BSHP<XmGridTrace> tracer;
  DynBitset activity;
  iCreateBareDefaultGrid(tracer, activity);
  // iCreateTwoTriangleUGrid's points, in order: (0, 0), (1, 0), (1, 1), (0, 1).
  const VecPt3d field = {a_west, a_east, a_east, a_west};
  tracer->AddGridScalarsAtTime(field, DataLocationEnum::LOC_POINTS, activity,
                               DataLocationEnum::LOC_POINTS, 0.0);
  tracer->AddGridScalarsAtTime(field, DataLocationEnum::LOC_POINTS, activity,
                               DataLocationEnum::LOC_POINTS, 10.0);
  return tracer;
} // iUnitSquareWestToEast
//------------------------------------------------------------------------------
/// \brief A calm where a trace crosses the boundary does not stop its coast.
///
/// The field dies away to nothing at the east edge, still at both time steps. The first step,
/// taken at (.5, 0), overshoots the edge and is cut back to it, landing where the field is
/// still -- which would stop a trace inside the grid, but the coast carries on at (.5, 0)
/// without using the field there.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testCalmAtTheCrossingDoesNotStopTheCoast()
{
  BSHP<XmGridTrace> tracer = iUnitSquareWestToEast({1, 0, 0}, {0, 0, 0});
  tracer->SetInitialDeltaTime(2);

  VecPt3d trace;
  VecDbl times;
  tracer->TracePoint({.5, .5, 0}, 0.0, trace, times);

  const VecPt3d expected = {{.5, .5, 0}, {1, .5, 0}, {5.5, .5, 0}};
  const VecDbl expectedTimes = {0, 1, 10};
  TS_ASSERT_EQUALS((int)GTEXIT_WAITING_FOR_TIME_STEP, (int)tracer->GetExitReason());
  TS_ASSERT_DELTA_VECPT3D(expected, trace, 1e-6);
  TS_ASSERT_DELTA_VEC(expectedTimes, times, 1e-6);
} // XmGridTraceUnitTests::testCalmAtTheCrossingDoesNotStopTheCoast
//------------------------------------------------------------------------------
/// \brief Returns a tracer over two unit quads in a row, the second inactive, with a cell
///        field due east at times 0 and 2, and a first step of 2.
/// \param[in] a_gap The distance between the quads; zero for neighbours sharing an edge
/// \return The tracer
//------------------------------------------------------------------------------
BSHP<XmGridTrace> iEastThroughADryQuad(double a_gap)
{
  VecPt3d points = {{0, 0, 0}, {1, 0, 0}, {1, 1, 0}, {0, 1, 0}};
  VecInt cells = {XMU_QUAD, 4, 0, 1, 2, 3};
  if (a_gap == 0)
  {
    // Neighbours share the edge at x = 1 rather than meeting along a seam of doubled points.
    points.insert(points.end(), {{2, 0, 0}, {2, 1, 0}});
    cells.insert(cells.end(), {XMU_QUAD, 4, 1, 4, 5, 2});
  }
  else
  {
    const double x = 1 + a_gap;
    points.insert(points.end(), {{x, 0, 0}, {x + 1, 0, 0}, {x + 1, 1, 0}, {x, 1, 0}});
    cells.insert(cells.end(), {XMU_QUAD, 4, 4, 5, 6, 7});
  }
  BSHP<XmGridTrace> tracer = XmGridTrace::New(XmUGrid::New(points, cells));
  tracer->SetInitialDeltaTime(2);
  const VecPt3d east(2, Pt3d(1, 0, 0));
  DynBitset activity;
  activity.push_back(true);
  activity.push_back(false);
  tracer->AddGridScalarsAtTime(east, DataLocationEnum::LOC_CELLS, activity,
                               DataLocationEnum::LOC_CELLS, 0.0);
  tracer->AddGridScalarsAtTime(east, DataLocationEnum::LOC_CELLS, activity,
                               DataLocationEnum::LOC_CELLS, 2.0);
  return tracer;
} // iEastThroughADryQuad
//------------------------------------------------------------------------------
/// \brief A step that crosses a dry cell on its way out of the grid stops at the dry cell.
///
/// The first step runs from the middle of the wet quad, across the dry quad on the boundary,
/// and out. It is the dry cell it meets first, so the trace stops at its edge rather than
/// coasting on from the far side of it.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testDryCellOnTheBoundaryStopsTheTrace()
{
  BSHP<XmGridTrace> tracer = iEastThroughADryQuad(0);

  VecPt3d trace;
  VecDbl times;
  tracer->TracePoint({.5, .5, 0}, 0.0, trace, times);

  const VecPt3d expected = {{.5, .5, 0}, {1, .5, 0}};
  const VecDbl expectedTimes = {0, .5};
  TS_ASSERT_EQUALS((int)GTEXIT_LEFT_GRID, (int)tracer->GetExitReason());
  TS_ASSERT_DELTA_VECPT3D(expected, trace, 1e-9);
  TS_ASSERT_DELTA_VEC(expectedTimes, times, 1e-9);
} // XmGridTraceUnitTests::testDryCellOnTheBoundaryStopsTheTrace
//------------------------------------------------------------------------------
/// \brief A step that leaves the grid and ends in a dry cell beyond a gap coasts on from
///        where it left.
///
/// It leaves the grid before it reaches the dry quad, so that is where it coasts from, over
/// the gap and the dry quad alike.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testLeavingAcrossAGapCoastsFromWhereItLeft()
{
  BSHP<XmGridTrace> tracer = iEastThroughADryQuad(1);

  VecPt3d trace;
  VecDbl times;
  tracer->TracePoint({.5, .5, 0}, 0.0, trace, times);

  const VecPt3d expected = {{.5, .5, 0}, {1, .5, 0}, {2.5, .5, 0}};
  const VecDbl expectedTimes = {0, .5, 2};
  TS_ASSERT_EQUALS((int)GTEXIT_WAITING_FOR_TIME_STEP, (int)tracer->GetExitReason());
  TS_ASSERT_DELTA_VECPT3D(expected, trace, 1e-9);
  TS_ASSERT_DELTA_VEC(expectedTimes, times, 1e-9);
} // XmGridTraceUnitTests::testLeavingAcrossAGapCoastsFromWhereItLeft
//------------------------------------------------------------------------------
/// \brief A seed on the edge of an inactive cell, heading into it, stops where it is.
///
/// Its first step leaves the field where it starts, into the dry quad rather than out of the
/// grid, so there is no step to take and nothing to coast from: the trace holds only the
/// seed, as GetTraceResults warns an entry can.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testSeedOnADryCellsEdgeStopsThere()
{
  BSHP<XmGridTrace> tracer = iEastThroughADryQuad(0);

  VecPt3d trace;
  VecDbl times;
  tracer->TracePoint({1, .5, 0}, 0.0, trace, times);

  const VecPt3d expected = {{1, .5, 0}};
  const VecDbl expectedTimes = {0};
  TS_ASSERT_EQUALS((int)GTEXIT_LEFT_GRID, (int)tracer->GetExitReason());
  TS_ASSERT_DELTA_VECPT3D(expected, trace, 1e-9);
  TS_ASSERT_DELTA_VEC(expectedTimes, times, 1e-9);
} // XmGridTraceUnitTests::testSeedOnADryCellsEdgeStopsThere
//------------------------------------------------------------------------------
/// \brief A trace that reaches an island coasts across it and on over the grid beyond.
///
/// A 3 x 3 grid of unit quads with the middle one missing. The field runs east up to x = 1
/// and north from x = 2. The trace leaves the west quad into the hole at (1, 1.5) and coasts
/// east, across the hole and on over the east quad, whose field would turn it north, to the
/// end of the window.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testReachingAnIslandCoastsAcrossIt()
{
  VecPt3d points;
  VecPt3d field;
  for (int j = 0; j < 4; ++j)
  {
    for (int i = 0; i < 4; ++i)
    {
      points.push_back(Pt3d(i, j, 0));
      field.push_back(i <= 1 ? Pt3d(1, 0, 0) : Pt3d(0, 1, 0));
    }
  }
  VecInt cells;
  for (int j = 0; j < 3; ++j)
  {
    for (int i = 0; i < 3; ++i)
    {
      if (i == 1 && j == 1)
        continue; // the island
      const int corner = j * 4 + i;
      cells.insert(cells.end(), {XMU_QUAD, 4, corner, corner + 1, corner + 5, corner + 4});
    }
  }
  BSHP<XmGridTrace> tracer = XmGridTrace::New(XmUGrid::New(points, cells));
  // Short enough that the first step ends on the island rather than jumping it.
  tracer->SetInitialDeltaTime(.75);
  const DynBitset allActive;
  tracer->AddGridScalarsAtTime(field, DataLocationEnum::LOC_POINTS, allActive,
                               DataLocationEnum::LOC_POINTS, 0.0);
  tracer->AddGridScalarsAtTime(field, DataLocationEnum::LOC_POINTS, allActive,
                               DataLocationEnum::LOC_POINTS, 4.0);

  VecPt3d trace;
  VecDbl times;
  tracer->TracePoint({.5, 1.5, 0}, 0.0, trace, times);

  const VecPt3d expected = {{.5, 1.5, 0}, {1, 1.5, 0}, {4.5, 1.5, 0}};
  const VecDbl expectedTimes = {0, .5, 4};
  TS_ASSERT_EQUALS((int)GTEXIT_WAITING_FOR_TIME_STEP, (int)tracer->GetExitReason());
  TS_ASSERT_DELTA_VECPT3D(expected, trace, 1e-9);
  TS_ASSERT_DELTA_VEC(expectedTimes, times, 1e-9);
} // XmGridTraceUnitTests::testReachingAnIslandCoastsAcrossIt
//------------------------------------------------------------------------------
/// \brief A particle held still on the boundary holds there, then leaves with the field.
///
/// The field spins up from rest, due east, and the seed sits on the east edge just after it
/// starts, at a still 1e-6. Coasting at that would carry it off at 1e-6 for good. It holds
/// instead, through its first step of .5, and leaves at the .500001 the field has picked up
/// to by then, coasting at that to the end of the window.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testStillParticleHoldsAtTheBoundary()
{
  BSHP<XmGridTrace> tracer;
  DynBitset activity;
  iCreateBareDefaultGrid(tracer, activity);
  tracer->SetInitialDeltaTime(.5);
  tracer->AddGridScalarsAtTime(VecPt3d(4, Pt3d(0, 0, 0)), DataLocationEnum::LOC_POINTS, activity,
                               DataLocationEnum::LOC_POINTS, 0.0);
  tracer->AddGridScalarsAtTime(VecPt3d(4, Pt3d(1, 0, 0)), DataLocationEnum::LOC_POINTS, activity,
                               DataLocationEnum::LOC_POINTS, 1.0);

  VecPt3d trace;
  VecDbl times;
  tracer->TracePoint({1, .5, 0}, 1e-6, trace, times);

  const VecPt3d expected = {{1, .5, 0}, {1 + .500001 * .499999, .5, 0}};
  const VecDbl expectedTimes = {1e-6, 1};
  TS_ASSERT_EQUALS((int)GTEXIT_WAITING_FOR_TIME_STEP, (int)tracer->GetExitReason());
  TS_ASSERT_DELTA_VECPT3D(expected, trace, 1e-6);
  TS_ASSERT_DELTA_VEC(expectedTimes, times, 1e-9);
} // XmGridTraceUnitTests::testStillParticleHoldsAtTheBoundary
//------------------------------------------------------------------------------
/// \brief A step that reaches the boundary but turns too sharply there is split, and the
///        trace goes on following the field.
///
/// The field (1 - x, x) turns from east to north across the unit square. A first step of 5
/// from (.1, .5) reaches the east edge at t = 1, where the field points about 84 degrees from
/// the step, so it is split. The split must leave nothing of the crossing behind: every step
/// before the one that finally leaves is taken at the field where it starts, as Euler steps
/// are, and the coast continues the one that leaves.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testCrossingStepThatSplitsFollowsTheField()
{
  BSHP<XmGridTrace> tracer = iUnitSquareWestToEast({1, 0, 0}, {0, 1, 0});
  tracer->SetInitialDeltaTime(5);
  tracer->SetMinDeltaTime(1e-6);

  VecPt3d trace;
  VecDbl times;
  tracer->TracePoint({.1, .5, 0}, 0.0, trace, times);

  TS_ASSERT_EQUALS((int)GTEXIT_WAITING_FOR_TIME_STEP, (int)tracer->GetExitReason());
  TS_ASSERT(trace.size() >= 4 && times.size() == trace.size());
  if (trace.size() < 4 || times.size() != trace.size())
    return;
  // Unsplit, the first step would have reached the edge at t = 1.
  TS_ASSERT(times[1] < 1 - 1e-6);
  for (size_t i = 0; i + 2 < trace.size(); ++i)
  {
    const double dt = times[i + 1] - times[i];
    TS_ASSERT_DELTA(1 - trace[i].x, (trace[i + 1].x - trace[i].x) / dt, 1e-5);
    TS_ASSERT_DELTA(trace[i].x, (trace[i + 1].y - trace[i].y) / dt, 1e-5);
  }
  const Pt3d& crossing = trace[trace.size() - 2];
  TS_ASSERT(EQ_TOL(crossing.x, 1.0, 1e-9) || EQ_TOL(crossing.y, 1.0, 1e-9));
  iAssertCoastsOnFromItsLastStep(trace, times);
} // XmGridTraceUnitTests::testCrossingStepThatSplitsFollowsTheField
//------------------------------------------------------------------------------
/// \brief A distance budget that runs out before the boundary ends the trace there.
///
/// The first step overshoots the east edge and is cut back to it, but the budget of .3 runs
/// out before it gets there, so the trace ends inside the grid rather than coasting.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testDistanceBudgetSpentBeforeTheBoundary()
{
  BSHP<XmGridTrace> tracer = iUnitSquareWestToEast({1, 0, 0}, {1, 0, 0});
  tracer->SetInitialDeltaTime(2);
  tracer->SetMaxTracingDistance(.3);

  VecPt3d trace;
  VecDbl times;
  tracer->TracePoint({.5, .5, 0}, 0.0, trace, times);

  const VecPt3d expected = {{.5, .5, 0}, {.8, .5, 0}};
  TS_ASSERT_EQUALS((int)GTEXIT_MAX_TRACING_DISTANCE, (int)tracer->GetExitReason());
  TS_ASSERT_DELTA_VECPT3D(expected, trace, 1e-9);
} // XmGridTraceUnitTests::testDistanceBudgetSpentBeforeTheBoundary
//------------------------------------------------------------------------------
/// \brief Measures the cost of tracing many seed points over a realistic grid.
///
/// This is the baseline for routing the "follow flow path" vector display option through
/// XmGridTrace: the display traces every visible glyph, so the number that matters is the
/// per-seed cost at glyph counts, not the cost of one trace. Three seed populations are
/// measured separately because they exercise different code:
///
///   interior  seeds far enough from the edge that no trace can reach it -- the pure
///             stepping cost, one point-location search a step where, as here, one serves
///             both time steps
///   boundary  seeds in a band along the edge, so traces run out of the domain and pay for
///             finding where: for each step that leaves, an XmUGrid2dPolylineDataExtractor
///             of the cells near it
///   mixed     seeds spread over the whole domain -- what the display actually does
///
/// The first lookup is timed apart from them, because it indexes the grid's cells for the rest.
///
/// Reported alongside wall time is the point-location search count, so a later optimization
/// can be shown to have removed searches rather than merely found a faster machine.
///
/// Seed count and grid size come from XMGT_BENCH_SEEDS and XMGT_BENCH_CELLS so a sweep
/// needs no recompile; the defaults are small enough to leave in the regular suite. The
/// assertions are deliberately loose -- this guards against order-of-magnitude
/// regressions, and a tight bound would only make the suite flaky on shared runners.
//------------------------------------------------------------------------------
void XmGridTraceUnitTests::testTraceBenchmark()
{
  const int seedCount = iEnvInt("XMGT_BENCH_SEEDS", 250);
  const int cellsPerSide = iEnvInt("XMGT_BENCH_CELLS", 200);
  const double length = 200.0;
  const double omega = 0.05; // vortex rate; reversed at the second time step
  const double drift = 1.0;  // uniform +x velocity, carries seeds off the +x edge
  const double timeStepInterval = 10.0;
  const double maxTracingDistance = 15.0;

  const auto setupStart = std::chrono::steady_clock::now();
  BenchmarkGrid grid = iBuildBenchmarkGrid(cellsPerSide, length);
  const auto gridBuilt = std::chrono::steady_clock::now();

  BSHP<XmGridTrace> tracer = XmGridTrace::New(grid.m_ugrid);
  tracer->SetVectorMultiplier(1);
  tracer->SetMaxTracingTime(timeStepInterval);
  tracer->SetMaxTracingDistance(maxTracingDistance);
  tracer->SetMinDeltaTime(.01);
  const double maxStep = 2.0;
  tracer->SetMaxChangeDistance(maxStep);
  tracer->SetMaxChangeVelocity(-1);
  tracer->SetMaxChangeDirectionInRadians(0.2);

  DynBitset pointActivity;
  pointActivity.resize(grid.m_points.size(), true);
  // The rotation reverses between the two steps, so a trace that spans them is genuinely
  // time dependent -- a single-timestep tracer cannot reproduce its path.
  VecPt3d vectors1 = iBenchmarkVectors(grid.m_points, omega, drift, length);
  VecPt3d vectors2 = iBenchmarkVectors(grid.m_points, -omega, drift, length);
  tracer->AddGridScalarsAtTime(vectors1, DataLocationEnum::LOC_POINTS, pointActivity,
                               DataLocationEnum::LOC_POINTS, 0.0);
  tracer->AddGridScalarsAtTime(vectors2, DataLocationEnum::LOC_POINTS, pointActivity,
                               DataLocationEnum::LOC_POINTS, timeStepInterval);
  const auto setupEnd = std::chrono::steady_clock::now();

  const double gridSeconds = std::chrono::duration<double>(gridBuilt - setupStart).count();
  const double scalarSeconds = std::chrono::duration<double>(setupEnd - gridBuilt).count();

  VecPt3d lookedUpAt, lookedUp;
  tracer->SampleVectors({{length / 2, length / 2, 0}}, 0.0, lookedUpAt, lookedUp);
  TS_ASSERT_EQUALS(size_t(1), lookedUp.size());
  const double firstLookupSeconds =
    std::chrono::duration<double>(std::chrono::steady_clock::now() - setupEnd).count();

  std::cout << std::fixed << std::setprecision(3) << "\n=== XmGridTrace trace benchmark ===\n"
            << "  grid            " << cellsPerSide << "x" << cellsPerSide << " quads, "
            << grid.m_points.size() << " points\n"
            << "  seeds per set   " << seedCount << "\n"
            << "  grid build      " << gridSeconds * 1e3 << " ms\n"
            << "  add 2 timesteps " << scalarSeconds * 1e3 << " ms\n"
            << "  first lookup    " << firstLookupSeconds * 1e3 << " ms\n"
            << std::flush;

  // No trace can travel maxTracingDistance from this band, so nothing exits the grid.
  const double interiorMargin = maxTracingDistance + 5.0;
  VecPt3d interiorSeeds =
    iBenchmarkSeeds(seedCount, interiorMargin, length - interiorMargin, 0.0, 0.0);
  // Seeds within a band of the edge; the hole rejects anything that is not in the band.
  const double boundaryBand = 5.0;
  VecPt3d boundarySeeds =
    iBenchmarkSeeds(seedCount, 0.5, length - 0.5, boundaryBand, length - boundaryBand);
  VecPt3d mixedSeeds = iBenchmarkSeeds(seedCount, 0.5, length - 0.5, 0.0, 0.0);

  BenchmarkStats interior, boundary, mixed;
  g_leavingSteps = g_leavingStepCells = 0;
  iRunTraceBenchmark(tracer, interiorSeeds, interior);
  iReportTraceBenchmark("interior", interior);
  const size_t interiorLeavingSteps = g_leavingSteps;
  iRunTraceBenchmark(tracer, boundarySeeds, boundary);
  iReportTraceBenchmark("boundary", boundary);
  // Read before the mixed run, whose seeds reach the edge too.
  const size_t boundaryLeavingSteps = g_leavingSteps;
  const size_t boundaryLeavingStepCells = g_leavingStepCells;
  std::cout << "    leaving steps   " << boundaryLeavingSteps << " (" << std::setprecision(1)
            << (double)boundaryLeavingStepCells / std::max<size_t>(boundaryLeavingSteps, 1)
            << " cells/step)\n";
  iRunTraceBenchmark(tracer, mixedSeeds, mixed);
  iReportTraceBenchmark("mixed", mixed);

  // Interior seeds cannot reach a boundary, so every one of them must trace.
  TS_ASSERT_EQUALS(interior.m_traced, seedCount);
  // Leaving the grid no longer costs a seed its polyline -- one that exits on its first step
  // coasts on from the boundary -- but a first step subdivided down to the min delta time
  // still comes back holding only the seed. Allow a small tail rather than asserting a false
  // invariant, but keep the bound tight enough that a real breakage in tracing still fails.
  TS_ASSERT(mixed.m_traced >= seedCount - 1 - seedCount / 1000);
  // The instrumentation itself has to be working, or the search counts mean nothing.
  TS_ASSERT(interior.m_searchCalls > (size_t)seedCount);
  // The boundary set must actually leave the grid, otherwise this benchmark silently
  // stops measuring the exit path it exists to measure. A trace that leaves coasts on and
  // ends like any other, so no exit reason shows it; the count of steps that left does.
  TS_ASSERT_EQUALS(size_t(0), interiorLeavingSteps);
  TS_ASSERT(boundaryLeavingSteps > 0);
  // Each is cut against the cells along it and the five extreme ones, however many the grid
  // has. A step crosses at most two sides of a cell for every cell's length it goes, and starts
  // in up to four.
  const double cellsPerStep = 2 * maxStep / (length / cellsPerSide) + 4 + 5;
  TS_ASSERT(boundaryLeavingStepCells <= boundaryLeavingSteps * cellsPerStep);
  // Order-of-magnitude guard only. Measured at ~0.1 ms/seed; 10 ms leaves room for a
  // debug build on a loaded machine while still catching a real algorithmic regression.
  TS_ASSERT(mixed.m_seconds * 1e3 / seedCount < 10.0);
} // XmGridTraceUnitTests::testTraceBenchmark

#endif