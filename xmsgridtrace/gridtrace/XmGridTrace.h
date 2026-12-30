#pragma once
//------------------------------------------------------------------------------
/// \file
/// \brief Contains the XmGridTrace Class and supporting data types.
/// \ingroup ugrid
/// \copyright (C) Copyright Aquaveo 2018. Distributed under FreeBSD License
/// (See accompanying file LICENSE or https://aqaveo.com/bsd/license.txt)
//------------------------------------------------------------------------------

//----- Included files ---------------------------------------------------------

// 3. Standard library headers

// 4. External library headers

// 5. Shared code headers
#include <xmscore/misc/base_macros.h>
#include <xmscore/misc/boost_defines.h>
#include <xmscore/misc/DynBitset.h>
#include <xmscore/stl/vector.h>
#include <xmsextractor/extractor/XmUGrid2dDataExtractor.h>

//----- Forward declarations ---------------------------------------------------

//----- Namespace declaration --------------------------------------------------

/// XMS Namespace
namespace xms
{
//----- Forward declarations ---------------------------------------------------
class XmUGrid;
class dyn_bitset;

//----- Constants / Enumerations -----------------------------------------------

/// \brief Why a trace stopped.
///
/// Reported per trace instead of the message string it replaced. A batch traces every
/// visible glyph -- tens of thousands of them -- and a caller has to be able to tell "ran
/// into dry cells, draw it short" from "spent its distance budget, this is the normal ending"
/// without comparing strings. The old messages could not support that anyway: they were
/// composed by appending, so no fixed string identified a case.
///
/// GTEXIT_ZERO_VELOCITY is relative to the field: still means a speed at most 1e-4 of the
/// fastest either loaded time step reaches anywhere on the grid, after the vector multiplier,
/// so a uniformly slow field traces just as a fast one does. The scale is one number for the
/// whole grid, so one fast location sets it for every other: a single cell 1e4 times faster
/// than the rest makes the rest still. Only locations interpolation can reach count, so an
/// inactive placeholder cannot do that, but a genuine outlier can.
///
/// ZERO_VELOCITY is also reserved for a field that is still under the particle at *both*
/// loaded time steps, which under linear time interpolation means still for the whole window.
/// A field that is still at the particle only for the moment -- one spinning up from rest, or
/// at a slack that falls on a loaded time step -- holds the particle in place instead: it moves
/// off again as the field picks up, or waits with GTEXIT_WAITING_FOR_TIME_STEP at the end of
/// the window. A reversal whose slack falls *between* loaded steps is a sharp turn instead, and
/// is subdivided like one: the trace crosses the slack only if min delta time lets the halving
/// get close enough to it, and otherwise stops with GTEXIT_MIN_DELTA_TIME, as it usually does
/// with the default min delta time of 1.
///
/// ZERO_VELOCITY stays terminal even though a time step not yet loaded might move the particle
/// again. The tracer cannot see past the second loaded step, and treating dead water as waiting
/// would keep every trace seeded in it alive, and every time step loading, for the rest of the
/// series.
///
/// Crossing the grid's boundary ends no trace, whether the boundary is the grid's outer edge
/// or the shore of a hole in it, such as an island. Past it there is no field, so the trace
/// coasts on in a straight line at the velocity it crossed with -- continuing its last step
/// without a bend -- and ends like any other, on a budget or waiting at the end of the window.
/// The coast keeps the z of the crossing, there being no surface to lay it on, and does not
/// follow the field again if its line passes back over the grid: a trace that reaches an
/// island coasts across it and on over the grid beyond, heedless of the field there. An
/// inactive cell is not the boundary: a trace still stops at its edge, with GTEXIT_LEFT_GRID,
/// including one it would cross on its way out of the grid. A calm where the trace crosses
/// does not stop it either, since the coast does not use the field there. A particle held
/// still by a calm field, as described above, does not leave at all: its step points wherever
/// interpolation noise does, so it holds at the boundary instead, and moves off when the field
/// picks up. A crossing is looked for only where a step ends with no field, so a hole or an
/// inactive cell narrower than a step can be stepped over; the max change distance bounds how
/// long a step can be.
enum XmGridTraceExitEnum {
  GTEXIT_NOT_STARTED,           ///< no stepping has happened yet
  GTEXIT_WAITING_FOR_TIME_STEP, ///< reached the 2nd loaded step; supply a later one to resume
  GTEXIT_MAX_TRACING_TIME,      ///< the trace spent its time budget
  GTEXIT_MAX_TRACING_DISTANCE,  ///< the trace spent its distance budget
  GTEXIT_LEFT_GRID,             ///< stepped into an inactive cell; the path stops at its edge
  GTEXIT_ZERO_VELOCITY,         ///< the field is still under the particle at both loaded steps
  GTEXIT_MIN_DELTA_TIME,        ///< subdividing reached the smallest allowed step
  GTEXIT_SEED_NOT_TRACEABLE,    ///< the seed has no field there, or its point or cell is inactive
  GTEXIT_EXTRACTION_FAILED      ///< a field lookup failed; the trace is discarded
};

//----- Structs / Classes ------------------------------------------------------

////////////////////////////////////////////////////////////////////////////////
class XmGridTrace
{
public:
  /// \brief Construct XmGridTrace for a UGrid.
  ///
  /// The tracer keeps the grid rather than a copy of it, along with what it learns of where the
  /// cells are, some of it from the first trace on. Changing the grid's points or cells after
  /// this makes that wrong, and traces with it: make a new tracer instead.
  /// \param[in] a_ugrid a ugrid
  static BSHP<XmGridTrace> New(std::shared_ptr<XmUGrid> a_ugrid);

  /// \brief Deconstruct XmGridTrace.
  virtual ~XmGridTrace();

  /// \brief Returns the vector multiplier
  /// \return the vector multiplier
  virtual double GetVectorMultiplier() const = 0;
  /// \brief Sets the vector multiplier
  /// \param[in] a_vectorMultiplier the new vector multiplier
  virtual void SetVectorMultiplier(const double a_vectorMultiplier) = 0;

  /// \brief Returns the Max Tracing Time
  /// \return the max tracing time
  virtual double GetMaxTracingTime() const = 0;
  /// \brief Sets the max tracing time
  /// \param[in] a_maxTracingTime the new max tracing time
  virtual void SetMaxTracingTime(const double a_maxTracingTime) = 0;

  /// \brief Returns the Max Tracing Distance
  /// \return the max tracing distance
  virtual double GetMaxTracingDistance() const = 0;
  /// \brief Sets the max tracing distance
  /// \param[in] a_maxTracingDistance the new max tracing distance
  virtual void SetMaxTracingDistance(const double a_maxTracingDistance) = 0;

  /// \brief Returns the min delta time
  /// \return the minimum time between trace steps
  virtual double GetMinDeltaTime() const = 0;
  /// \brief Sets the min delta time
  /// \param[in] a_minDeltaTime the new min delta time
  virtual void SetMinDeltaTime(const double a_minDeltaTime) = 0;

  /// \brief Returns the max change distance
  /// \return the maximum change in distance between trace steps
  virtual double GetMaxChangeDistance() const = 0;
  /// \brief Sets the max change distance
  /// \param[in] a_maxChangeDistance the new max change distance
  virtual void SetMaxChangeDistance(const double a_maxChangeDistance) = 0;

  /// \brief Returns the max change in velcoity
  /// \return the maximum change in velocity between trace steps
  virtual double GetMaxChangeVelocity() const = 0;
  /// \brief Sets the max change in velocity
  /// \param[in] a_maxChangeVelocity the new max change in velocity
  virtual void SetMaxChangeVelocity(const double a_maxChangeVelocity) = 0;

  /// \brief Returns the max change in direction in radians
  /// \return the maximum change in direction between trace steps
  virtual double GetMaxChangeDirectionInRadians() const = 0;
  /// \brief Sets the max change in direction in radians
  ///
  /// Applies only between two velocities the field actually measures. A step that begins or
  /// ends with a still velocity is never split for direction: what is left of a still vector
  /// is interpolation noise, and the angle between noise and a real velocity says nothing
  /// about how sharply the flow turns. XmGridTraceExitEnum documents what counts as still.
  /// \param[in] a_maxChangeDirection the new max change in direction in radians
  virtual void SetMaxChangeDirectionInRadians(const double a_maxChangeDirection) = 0;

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
  ///         not one per point or cell of the grid, whichever it is said to be on. The time steps
  ///         are left as they were.
  virtual void AddGridScalarsAtTime(const VecPt3d& a_scalars,
                                    DataLocationEnum a_scalarLoc,
                                    const xms::DynBitset& a_activity,
                                    DataLocationEnum a_activityLoc,
                                    double a_time) = 0;

  /// \brief Runs the Grid Trace for a point
  ///
  /// Each position on the grid takes its z from the grid's surface there, as GetTraceResults
  /// describes.
  /// \param[in] a_pt The starting point of the trace
  /// \param[in] a_ptTime The starting time of the trace
  /// \param[out] a_outTrace the resultant positions at each step
  /// \param[out] a_outTimes the resultant times at each step
  virtual void TracePoint(const Pt3d& a_pt,
                          const double& a_ptTime,
                          VecPt3d& a_outTrace,
                          VecDbl& a_outTimes) = 0;

  /// \brief Begins tracing a batch of seeds against the currently loaded time steps.
  ///
  /// A trace runs only as far as the second loaded time step, because that is as far as the
  /// field is known. Supply the next time step with AddGridScalarsAtTime and call
  /// ContinueTraces to carry every unfinished trace onward; the two-step window means memory
  /// stays bounded however long the series is, and the caller reads time steps only as the
  /// traces actually need them:
  ///
  /// \code
  /// tracer->StartTraces(seeds, seedTimes);
  /// while (tracer->ContinueTraces() > 0 && series.HasNext())
  ///   tracer->AddGridScalarsAtTime(series.Next(), ...);
  /// tracer->GetTraceResults(traces, times, reasons);
  /// \endcode
  ///
  /// Stopping early is legitimate: traces still waiting simply end where they got to, with
  /// GTEXIT_WAITING_FOR_TIME_STEP. Calling ContinueTraces twice without supplying a time step
  /// in between does no useful work.
  ///
  /// One batch is in flight per tracer, because the time step window it runs against is
  /// itself state on the tracer. Starting a batch discards any previous one.
  ///
  /// Release times may be staggered, including past the loaded window: a seed whose time is
  /// later than the second loaded step simply waits, with GTEXIT_WAITING_FOR_TIME_STEP, and
  /// starts once a window covering it is supplied.
  ///
  /// \param[in] a_pts The starting point of each trace
  /// \param[in] a_ptTimes The starting time of each trace; must be one per point, or the
  ///            batch is refused entirely
  virtual void StartTraces(const VecPt3d& a_pts, const VecDbl& a_ptTimes) = 0;

  /// \brief Advances every unfinished trace as far as the loaded time steps allow.
  /// \return How many traces are waiting on a later time step. Zero means every trace has
  ///         ended for a reason that more data cannot change.
  virtual int ContinueTraces() = 0;

  /// \brief Copies out the batch traced so far. Valid at any point, complete once
  ///        ContinueTraces has returned zero.
  ///
  /// An entry can hold fewer than two points: a seed on the edge of an inactive cell that
  /// steps straight into it can yield only the seed itself, so callers must not assume one
  /// usable polyline per seed. Leaving the grid is not such a case; the trace coasts on past
  /// the boundary (see XmGridTraceExitEnum).
  ///
  /// Every position on the grid has the grid's z at its x and y, the seed's included,
  /// whatever z the seed was given; past the boundary a coasting trace keeps the z it crossed
  /// with, there being no surface. Where the field was looked up, the z is interpolated in
  /// the same triangle, with the same weights, so it costs no search of its own; the end of a
  /// path cut short by the max tracing distance inside the grid, where it was not, is searched
  /// for in the same triangulation.
  ///
  /// A cell-located field is triangulated as each cell's centroid fan -- triangles around its
  /// area centroid, which sits at the mean of the cell's point elevations, or ear cut where
  /// that centroid falls outside the cell -- which is the triangulation a display draws the
  /// grid with. A point-located field is triangulated between the grid's own points, so the z
  /// comes from the points' elevations; across a cell that is not planar, that can differ
  /// from the drawn fan. When the two loaded time steps are located differently, the earlier
  /// one's triangulation decides.
  ///
  /// \param[out] a_outTraces The positions of each trace, one entry per seed
  /// \param[out] a_outTimes The times of each trace, parallel to and the same length as the
  ///             matching entry of a_outTraces
  /// \param[out] a_outExitReasons Why each trace stopped, one entry per seed
  virtual void GetTraceResults(std::vector<VecPt3d>& a_outTraces,
                               std::vector<VecDbl>& a_outTimes,
                               std::vector<XmGridTraceExitEnum>& a_outExitReasons) const = 0;
  /// \brief Returns why the last trace operation ended.
  ///
  /// The single-point TracePoint reports through this what GetTraceResults reports per seed.
  /// GTEXIT_WAITING_FOR_TIME_STEP means the path stops early because the field is not known
  /// past the second loaded time step, not that the particle came to rest -- a distinction
  /// TracePoint cannot otherwise express.
  /// \return the exit reason of the last trace operation
  virtual XmGridTraceExitEnum GetExitReason() const = 0;

  /// \brief Returns a human-readable description of what ended the last trace operation.
  ///        Use GetExitReason or GetTraceResults to make decisions; this is for display.
  /// \return the exit message of the last trace operation
  virtual const std::string& GetExitMessage() const = 0;

  //----------------------------------------------------------------------------
  /// \brief The speed of the field at each seed of the batch, when it was released
  ///
  /// Reports the batch, exactly as GetTraceResults does: empty before a batch is started and
  /// after one is refused, and untouched by TracePoint, which traces through its own state.
  ///
  /// Recorded when the seed is first evaluated, before the vector multiplier is applied, so
  /// it describes the field rather than the tracing. A caller sizing a glyph by speed wants
  /// this: the tracer already interpolates the field at the seed to start the trace, so
  /// asking it is free, where interpolating again outside would mean a second point-location
  /// search per seed against the same triangulation.
  ///
  /// Two components, because the tracer is two-dimensional -- it never reads or writes a z
  /// velocity -- so this is sqrt(vx*vx + vy*vy) and not a three-component norm.
  ///
  /// A seed the tracer never evaluated reports XM_NODATA rather than zero. Zero is a legal
  /// speed -- a seed in still water measures it, whether the trace then stops with
  /// GTEXIT_ZERO_VELOCITY or holds until the field picks up -- so the two must not share a
  /// value. XM_NODATA covers every unevaluated case alike: not
  /// started, waiting for a later time step, not traceable, and extraction failed. Which one
  /// it was is in GetTraceResults' exit reasons.
  ///
  /// \param[out] a_outMagnitudes The seed speeds, one per seed, parallel to GetTraceResults
  virtual void GetSeedMagnitudes(VecDbl& a_outMagnitudes) const = 0;

  //----------------------------------------------------------------------------
  /// \brief The field at each of a set of points that has one, without tracing any of them
  ///
  /// The interpolation a trace step already performs -- one point-location search per
  /// point among the grid's triangles, then the two bracketing time steps blended
  /// at a_time -- exposed for callers that want the field rather than a path through it.
  ///
  /// The case this exists for is a display that draws a glyph per position on a moving
  /// set of positions: the field has to be resampled wherever they land, whether or not
  /// those glyphs go on to follow the flow.
  ///
  /// Only the points that resolved are reported, each beside its own vector, so a caller
  /// gets position-paired output and never handles a no-data marker. A set of positions
  /// covering a view is mostly outside the grid or over inactive cells; reporting those
  /// would hand every caller the same filtering step, and one that forgot it would take
  /// XM_NODATA for a velocity. Both outputs are subsets of a_pts' order, so a caller that
  /// does want to know which of its points missed can walk the two in step.
  ///
  /// Batched because the tracer's search scratch is reused across the batch instead of
  /// reallocated per point, and because a per-point call across a language boundary
  /// costs more than the search it would perform.
  ///
  /// Two time steps are required, as tracing requires them. With fewer, nothing is
  /// reported rather than a partial answer.
  ///
  /// One tracer serves one thread at a time, as everything else on it does: the
  /// point-location search writes scratch held on the tracer, so concurrent calls race on
  /// it even though this one is const.
  ///
  /// Reports the field, not the tracing: the vector multiplier is not applied, matching
  /// GetSeedMagnitudes. The z component of every reported vector is zero; the tracer is
  /// two-dimensional and never reads or writes one. The reported points are the caller's
  /// own, echoed unchanged, z included.
  ///
  /// Declared after GetSeedMagnitudes so that adding it appended a vtable slot rather than
  /// shifting the ones above it.
  ///
  /// \param[in] a_pts The points to sample
  /// \param[in] a_time The time to sample at, blended between the two loaded steps. A time
  /// outside them is clamped to the nearer one, which is where a trace given the same time
  /// comes to rest
  /// \param[out] a_outPts The points that had a value, a subset of a_pts in the order given
  /// \param[out] a_outVectors The field at each, parallel to a_outPts
  virtual void SampleVectors(const VecPt3d& a_pts,
                             double a_time,
                             VecPt3d& a_outPts,
                             VecPt3d& a_outVectors) const = 0;

  //----------------------------------------------------------------------------
  /// \brief Returns the step size a trace begins with.
  /// \return the initial delta time, or a value <= 0 when it is derived from the field
  virtual double GetInitialDeltaTime() const = 0;
  /// \brief Sets the step size a trace begins with.
  ///
  /// Zero or negative, the default, derives it from the field: the max change distance over
  /// the seed's speed, or over the fastest speed in the loaded time steps where the seed is
  /// still, so the first step covers at most the max change distance whatever unit time is
  /// in. The first step is 1.0 in the time series' units where there is nothing to derive it
  /// from: with no max change distance, or in a field still everywhere in both loaded steps.
  /// A step too long for the window is shortened to the window's end, as every step is.
  ///
  /// 1.0 was the only first step before this existed. On a time axis in days that was harmless,
  /// because the distance cap shrank it at once. On an axis in seconds it was one second of a
  /// window that could be a day long. A positive value restores a fixed step, which is what a
  /// caller that pinned its results to the old first step needs.
  ///
  /// Declared last, after SampleVectors, so that adding these appends vtable slots rather than
  /// shifting the ones above them.
  ///
  /// \param[in] a_initialDeltaTime the first step, or <= 0 to derive it from the field
  virtual void SetInitialDeltaTime(double a_initialDeltaTime) = 0;

  //----------------------------------------------------------------------------
  /// \brief Begins tracing a batch seeded at grid points or cells rather than at positions.
  ///
  /// StartTraces in every other respect: the same batch, advanced by ContinueTraces and read
  /// back by GetTraceResults and GetSeedMagnitudes, one entry per index in the order given.
  ///
  /// A point seed starts at the point. A cell seed starts at the mean of the cell's points --
  /// not XmUGrid::GetCellCentroid, which weights by area -- because that is where a display
  /// that draws one glyph per cell puts the glyph.
  ///
  /// A point seed traces only if some cell around it is active, and a cell seed only if the
  /// cell itself is, where a cell is active as it is for looking the field up: from cell
  /// activity as given, or from point activity as a cell whose points are all active. The seed
  /// must be active at both loaded time steps. That is judged by the index, not by where the
  /// seed lands, so a caller can tell from its own activity which seeds cannot trace. It is
  /// not the whole story: a seed also needs a field where it lands, which the point mean of a
  /// concave cell may not have, and an empty cell has no point mean at all. Every seed that
  /// does not trace keeps its slot, with an empty path, GTEXIT_SEED_NOT_TRACEABLE, and an
  /// XM_NODATA seed magnitude, so a caller can pair each result with its index by position
  /// alone.
  ///
  /// The batch is refused entirely, as StartTraces refuses mismatched times, when a_indexLoc
  /// is neither LOC_POINTS nor LOC_CELLS, when a_ptTimes is not one per index, or when any
  /// index is not a point or cell of the grid. A caller that gets one of these wrong has a
  /// bug, and a partial batch would hide it.
  ///
  /// Declared last, after SetInitialDeltaTime, so that adding it appended a vtable slot rather
  /// than shifting the ones above it.
  ///
  /// \param[in] a_indices The point or cell of each seed
  /// \param[in] a_indexLoc LOC_POINTS for point indices, LOC_CELLS for cell indices
  /// \param[in] a_ptTimes The starting time of each trace, one per index
  /// \return false if the batch was refused, leaving no batch in flight
  virtual bool StartTracesAtIndices(const VecInt& a_indices,
                                    DataLocationEnum a_indexLoc,
                                    const VecDbl& a_ptTimes) = 0;

private:
  XM_DISALLOW_COPY_AND_ASSIGN(XmGridTrace)

protected:
  XmGridTrace();
};

//----- Function prototypes ----------------------------------------------------

/// \brief Returns a human-readable description of an exit reason.
/// \param[in] a_reason The exit reason
/// \return a description suitable for a log or a tooltip
const char* XmGridTraceExitReasonToString(XmGridTraceExitEnum a_reason);

} // namespace xms
