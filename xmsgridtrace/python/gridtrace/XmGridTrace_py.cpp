//------------------------------------------------------------------------------
/// \file
/// \brief
/// \copyright (C) Copyright Aquaveo 2018. Distributed under FreeBSD License
/// (See accompanying file LICENSE or https://aqaveo.com/bsd/license.txt)
//------------------------------------------------------------------------------

//----- Included files ---------------------------------------------------------
#include <pybind11/pybind11.h>
#include <pybind11/numpy.h>
#include <boost/shared_ptr.hpp>
#include <xmscore/python/misc/PyUtils.h>
#include <xmscore/misc/DynBitset.h>
#include <xmscore/stl/vector.h>
#include <xmsgrid/ugrid/XmUGrid.h>
#include <xmsgridtrace/gridtrace/XmGridTrace.h>
#include <xmsextractor/extractor/XmUGrid2dDataExtractor.h>

//----- Namespace declaration --------------------------------------------------
namespace py = pybind11;

//----- Internal functions -----------------------------------------------------
namespace
{
//------------------------------------------------------------------------------
/// \brief Reads a location argument: 'points' or 'cells'.
/// \param[in] a_loc The string a caller passed
/// \return LOC_POINTS or LOC_CELLS, or LOC_UNKNOWN for any other string, 'unknown' included;
///         each caller decides which of those it accepts
//------------------------------------------------------------------------------
xms::DataLocationEnum iLocFromString(const std::string& a_loc)
{
  if (a_loc == "points")
    return xms::DataLocationEnum::LOC_POINTS;
  if (a_loc == "cells")
    return xms::DataLocationEnum::LOC_CELLS;
  return xms::DataLocationEnum::LOC_UNKNOWN;
} // iLocFromString
//------------------------------------------------------------------------------
/// \brief Reads vectors from a numpy array of float32, straight from its memory.
/// \param[in] a_vectors What the caller passed
/// \param[out] a_out The vectors, with a z of 0 where the array has no third column. Left alone
///            if the array is not one of these.
/// \return True if a_vectors is an array of float32 with two or three columns
//------------------------------------------------------------------------------
bool iVectorsFromFloatArray(const py::iterable& a_vectors, xms::VecPt3d& a_out)
{
  if (!py::isinstance<py::array_t<float>>(a_vectors))
    return false;
  const auto array = py::reinterpret_borrow<py::array_t<float>>(a_vectors);
  if (array.ndim() != 2 || (array.shape(1) != 2 && array.shape(1) != 3))
    return false;
  const auto rows = array.unchecked<2>();
  const bool hasZ = rows.shape(1) == 3;
  a_out.resize(rows.shape(0));
  for (py::ssize_t i = 0; i < rows.shape(0); ++i)
    a_out[i] = xms::Pt3d(rows(i, 0), rows(i, 1), hasZ ? rows(i, 2) : 0.0);
  return true;
} // iVectorsFromFloatArray
//------------------------------------------------------------------------------
/// \brief Reads a time step's vectors.
///
/// A whole grid's worth is millions, so a plain array is read from its memory rather than one
/// Python object at a time. xmscore does that for float64 but not for float32, which is what
/// datasets hold. A subclass goes the slow way, as anything else iterable does: a masked array's
/// memory, for one, says nothing of its mask. xmscore treats a subclass of float64 the same.
/// \param[in] a_vectors The vectors: an array, or an iterable of iterables
/// \return The vectors
//------------------------------------------------------------------------------
boost::shared_ptr<xms::VecPt3d> iVectorsFromPy(const py::iterable& a_vectors)
{
  if (py::type::handle_of(a_vectors).is(py::module_::import("numpy").attr("ndarray")))
  {
    boost::shared_ptr<xms::VecPt3d> vectors(new xms::VecPt3d);
    if (iVectorsFromFloatArray(a_vectors, *vectors))
      return vectors;
  }
  return xms::VecPt3dFromPyIter(a_vectors);
} // iVectorsFromPy
} // namespace

//----- Python Interface -------------------------------------------------------
PYBIND11_DECLARE_HOLDER_TYPE(T, boost::shared_ptr<T>);

void initXmGridTrace(py::module &m) {
  const char* XmGridTrace_doc = R"pydoc(
        Class in which the flow trace of a point between 2 velocity vector time 
        steps on an XmGrid is calculated and the velocity vectors can be 
        assigned to either the points or to the cells.
    )pydoc";
    py::class_<xms::XmGridTrace, boost::shared_ptr<xms::XmGridTrace>> gridtrace(
      m, "GridTrace", XmGridTrace_doc);

  // ---------------------------------------------------------------------------
  // function: __init__
  // ---------------------------------------------------------------------------
  gridtrace.def(py::init([](std::shared_ptr<xms::XmUGrid> ugrid,
                py::object vector_multiplier, py::object max_tracing_time,
                py::object max_tracing_distance, py::object min_delta_time,
                py::object max_change_distance, py::object max_change_velocity,
                py::object max_change_direction_in_radians, py::object initial_delta_time)
      {
        boost::shared_ptr<xms::XmGridTrace> rval(xms::XmGridTrace::New(ugrid));
        if (!vector_multiplier.is_none())
        {
          rval->SetVectorMultiplier(vector_multiplier.cast<double>());
        }
        if (!max_tracing_time.is_none())
        {
          rval->SetMaxTracingTime(max_tracing_time.cast<double>());
        }
        if (!max_tracing_distance.is_none())
        {
          rval->SetMaxTracingDistance(max_tracing_distance.cast<double>());
        }
        if (!min_delta_time.is_none())
        {
          rval->SetMinDeltaTime(min_delta_time.cast<double>());
        }
        if (!max_change_distance.is_none())
        {
          rval->SetMaxChangeDistance(max_change_distance.cast<double>());
        }
        if (!max_change_velocity.is_none())
        {
          rval->SetMaxChangeVelocity(max_change_velocity.cast<double>());
        }
        if (!max_change_direction_in_radians.is_none())
        {
          rval->SetMaxChangeDirectionInRadians(max_change_direction_in_radians.cast<double>());
        }
        if (!initial_delta_time.is_none())
        {
          rval->SetInitialDeltaTime(initial_delta_time.cast<double>());
        }
        return rval;
      }), py::arg("ugrid"), py::arg("vector_multiplier") = py::none(), py::arg("max_tracing_time") = py::none(),
          py::arg("max_tracing_distance") = py::none(), py::arg("min_delta_time") = py::none(),
          py::arg("max_change_distance") = py::none(), py::arg("max_change_velocity") = py::none(),
          py::arg("max_change_direction_in_radians") = py::none(),
          py::arg("initial_delta_time") = py::none());

  // -------------------------------------------------------------------------
  // function: __repr__
  // -------------------------------------------------------------------------
  gridtrace.def("__repr__", [](xms::XmGridTrace &self) {
    std::stringstream ss;
    ss << "vector_multiplier: " << self.GetVectorMultiplier() << "\n";
    ss << "max_tracing_time: " << self.GetMaxTracingTime() << "\n";
    ss << "max_tracing_distance: " << self.GetMaxTracingDistance() << "\n";
    ss << "min_delta_time: " << self.GetMinDeltaTime() << "\n";
    ss << "max_change_distance: " << self.GetMaxChangeDistance() << "\n";
    ss << "max_change_velocity: " << self.GetMaxChangeVelocity() << "\n";
    ss << "max_change_direction_in_radians: " << self.GetMaxChangeDirectionInRadians() << "\n";
    ss << "initial_delta_time: " << self.GetInitialDeltaTime();
    return ss.str();
  });


  // ---------------------------------------------------------------------------
  // property: get_vector_multiplier
  // ---------------------------------------------------------------------------
  const char* vector_multiplier_doc = R"pydoc(
      The vector multiplier.
  )pydoc";
  gridtrace.def_property("vector_multiplier",
      [](xms::XmGridTrace &self) -> double
      {
        return self.GetVectorMultiplier();
      },
      [](xms::XmGridTrace &self, double vector_multiplier)
      {
        self.SetVectorMultiplier(vector_multiplier);
      },
      vector_multiplier_doc);

  // ---------------------------------------------------------------------------
  // property: max_tracing_time
  // ---------------------------------------------------------------------------
  const char* max_tracing_time_doc = R"pydoc(
      The max tracing time.
  )pydoc";
  gridtrace.def_property("max_tracing_time",
      [](xms::XmGridTrace &self) -> double
      {
        return self.GetMaxTracingTime();
      },
      [](xms::XmGridTrace &self, double max_tracing_time)
      {
        self.SetMaxTracingTime(max_tracing_time);
      },
      max_tracing_time_doc);

  // ---------------------------------------------------------------------------
  // property: max_tracing_distance
  // ---------------------------------------------------------------------------
  const char* max_tracing_distance_doc = R"pydoc(
      The max tracing distance.
  )pydoc";
  gridtrace.def_property("max_tracing_distance",
      [](xms::XmGridTrace &self) -> double
      {
        return self.GetMaxTracingDistance();
      },
      [](xms::XmGridTrace &self, double max_tracing_distance)
      {
        self.SetMaxTracingDistance(max_tracing_distance);
      },
      max_tracing_distance_doc);

  // ---------------------------------------------------------------------------
  // property: min_delta_time
  // ---------------------------------------------------------------------------
  const char* min_delta_time_doc = R"pydoc(
      The min delta time.
  )pydoc";
  gridtrace.def_property("min_delta_time",
      [](xms::XmGridTrace &self) -> double
      {
        return self.GetMinDeltaTime();
      },
      [](xms::XmGridTrace &self, double min_delta_time)
      {
        self.SetMinDeltaTime(min_delta_time);
      },
      min_delta_time_doc);

  // ---------------------------------------------------------------------------
  // property: max_change_distance
  // ---------------------------------------------------------------------------
  const char* max_change_distance_doc = R"pydoc(
      The max change distance.
  )pydoc";
  gridtrace.def_property("max_change_distance",
      [](xms::XmGridTrace &self) -> double
      {
        return self.GetMaxChangeDistance();
      },
      [](xms::XmGridTrace &self, double max_change_distance)
      {
        self.SetMaxChangeDistance(max_change_distance);
      },
      max_change_distance_doc);

  // ---------------------------------------------------------------------------
  // property: max_change_velocity
  // ---------------------------------------------------------------------------
  const char* max_change_velocity_doc = R"pydoc(
      The max change velocity.
  )pydoc";
  gridtrace.def_property("max_change_velocity",
      [](xms::XmGridTrace &self) -> double
      {
        return self.GetMaxChangeVelocity();
      },
      [](xms::XmGridTrace &self, double max_change_velocity)
      {
        self.SetMaxChangeVelocity(max_change_velocity);
      },
      max_change_velocity_doc);

  // ---------------------------------------------------------------------------
  // property: max_change_direction_in_radians
  // ---------------------------------------------------------------------------
  const char* max_change_direction_in_radians_doc = R"pydoc(
      The max change direction in radians.
  )pydoc";
  gridtrace.def_property("max_change_direction_in_radians",
      [](xms::XmGridTrace &self) -> double
      {
        return self.GetMaxChangeDirectionInRadians();
      },
      [](xms::XmGridTrace &self, double max_change_direction_in_radians)
      {
        self.SetMaxChangeDirectionInRadians(max_change_direction_in_radians);
      },
      max_change_direction_in_radians_doc);

  // ---------------------------------------------------------------------------
  // property: initial_delta_time
  // ---------------------------------------------------------------------------
  const char* initial_delta_time_doc = R"pydoc(
      The step size a trace begins with. Zero or negative, the default, derives it from
      the field so the first step covers at most max_change_distance whatever unit time
      is in: max_change_distance over the seed's speed, or over the fastest speed in the
      loaded time steps where the seed is still. With no max_change_distance, or in a
      field still everywhere, the first step is 1.0. A positive value fixes it. Both are
      in the time series' units.
  )pydoc";
  gridtrace.def_property("initial_delta_time",
      [](xms::XmGridTrace &self) -> double
      {
        return self.GetInitialDeltaTime();
      },
      [](xms::XmGridTrace &self, double initial_delta_time)
      {
        self.SetInitialDeltaTime(initial_delta_time);
      },
      initial_delta_time_doc);







  // ---------------------------------------------------------------------------
  // function: add_grid_scalars_at_time
  // ---------------------------------------------------------------------------
  const char* add_grid_scalars_at_time_doc = R"pydoc(
      Assigns velocity vectors to each point or cell for a time step,
      keeping the previous step, and dropping the one before that
      for a maximum of two time steps.

      Args:
          scalars (iterable): The velocity vectors. A numpy array of float32 or float64, with a
              row for each and two or three columns, is much the fastest to pass for a large grid.

          scalar_loc (string): Whether the vectors are assigned to cells or points. 'unknown' is
              taken as 'cells'.

          cell_activity (iterable): Whether each cell or point is active. Empty means all are.

          activity_loc (string): Whether the activities are assigned to cells or points. If
              'unknown', cell_activity is ignored and everything is active.

          time (float): The time of the scalars.

      Raises:
          ValueError: If either location is not 'points', 'cells' or 'unknown', or if scalars, or
              cell_activity that is not empty or ignored, is not one per point or cell of the
              grid, whichever it is said to be on. The time steps are left as they were.
  )pydoc";
  gridtrace.def("add_grid_scalars_at_time", [](xms::XmGridTrace &self, 
          py::iterable vel_scalars,
          std::string scalar_loc,
          py::iterable cell_activity,
          std::string activity_loc,
          double time) {

            const xms::DataLocationEnum scalar_loc_e = iLocFromString(scalar_loc);
            if (scalar_loc_e == xms::DataLocationEnum::LOC_UNKNOWN && scalar_loc != "unknown")
            {
              std::string msg = "nodal_func_type string must be one of 'points', 'cells', "
                                "'unknown' not " + scalar_loc;
              throw py::value_error(msg);
            }

            const xms::DataLocationEnum activity_loc_e = iLocFromString(activity_loc);
            if (activity_loc_e == xms::DataLocationEnum::LOC_UNKNOWN && activity_loc != "unknown")
            {
              std::string msg = "nodal_func_type string must be one of 'points', 'cells', "
                                "'unknown' not " + activity_loc;
              throw py::value_error(msg);
            }

            boost::shared_ptr<xms::VecPt3d> scalars = iVectorsFromPy(vel_scalars);
            xms::DynBitset activity = xms::DynamicBitsetFromPyIter(cell_activity);
            self.AddGridScalarsAtTime(*scalars, scalar_loc_e, activity,
              activity_loc_e, time);
            return;
          }, add_grid_scalars_at_time_doc, py::arg("scalars"), 
          py::arg("scalar_loc"), py::arg("cell_activity"), py::arg("activity_loc"),
           py::arg("time"));
  // ---------------------------------------------------------------------------
  // function: trace_point
  // ---------------------------------------------------------------------------
  const char* trace_point_doc = R"pydoc(
      Runs the Grid Trace for a point.

      Each position on the grid takes its z from the grid's surface there, as
      get_trace_results describes, so the z of pt is not used.

      Args:
          pt (iterable): The starting point of the trace.

          pt_time (float): The starting time of the trace.

      Returns:
          iterable: Contains the resultant positions at each step and the resultant times at each step.
  )pydoc";
  gridtrace.def("trace_point", [](xms::XmGridTrace &self, py::iterable pt, 
    double pt_time) -> py::iterable {
          xms::Pt3d point = xms::Pt3dFromPyIter(pt);
          xms::VecPt3d outTrace;
          xms::VecDbl outTimes;
          self.TracePoint(point, pt_time, outTrace, outTimes);
          py::iterable resultTrace = xms::PyIterFromVecPt3d(outTrace);
          py::iterable resultTimes = xms::PyIterFromVecDbl(outTimes);
          return py::make_tuple(resultTrace, resultTimes);
        }, trace_point_doc, py::arg("pt"), py::arg("pt_time"));
  // ---------------------------------------------------------------------------
  // function: get_exit_message
  // ---------------------------------------------------------------------------
  const char* get_exit_message_doc = R"pydoc(
      Returns a message describing what caused trace to exit.

      Returns:
          str: The exit message of the last TracePoint operation.
  )pydoc";
  gridtrace.def("get_exit_message", &xms::XmGridTrace::GetExitMessage,
    get_exit_message_doc);
  // ---------------------------------------------------------------------------
  // function: get_exit_reason
  // ---------------------------------------------------------------------------
  const char* get_exit_reason_doc = R"pydoc(
      Returns why the last trace operation ended.

      Prefer this over get_exit_message when deciding what to do with a trace; the message
      is for display. WAITING_FOR_TIME_STEP means the path stops early because the field is
      not known past the second loaded time step, not that the particle came to rest.

      Returns:
          exit_reason_enum: The exit reason of the last trace operation.
  )pydoc";
  gridtrace.def("get_exit_reason", &xms::XmGridTrace::GetExitReason,
    get_exit_reason_doc);
  // ---------------------------------------------------------------------------
  // function: start_traces
  // ---------------------------------------------------------------------------
  const char* start_traces_doc = R"pydoc(
      Begins tracing a batch of seeds against the currently loaded time steps.

      A trace runs only as far as the second loaded time step, because that is as far as
      the field is known. Supply the next time step with add_grid_scalars_at_time and call
      continue_traces to carry every unfinished trace onward::

          tracer.start_traces(seeds, seed_times)
          while tracer.continue_traces() > 0:
              step = series.next()
              if step is None:
                  break
              tracer.add_grid_scalars_at_time(*step)
          traces, times, reasons = tracer.get_trace_results()

      Stopping early is fine: traces still waiting end where they got to. One batch is in
      flight per tracer; starting a batch discards any previous one.

      Only the x and y of each point are used; every position a trace returns on the grid
      takes its z from the grid's surface (see get_trace_results).

      Args:
          pts (iterable): The starting point of each trace.

          pt_times (iterable): The starting time of each trace, one per point.
  )pydoc";
  gridtrace.def("start_traces", [](xms::XmGridTrace &self, py::iterable pts,
    py::iterable pt_times) {
          boost::shared_ptr<xms::VecPt3d> points = xms::VecPt3dFromPyIter(pts);
          boost::shared_ptr<xms::VecDbl> times = xms::VecDblFromPyIter(pt_times);
          if (points->size() != times->size())
          {
            // Refuse it through StartTraces first. That clears the batch before validating,
            // and "starting a batch discards any previous one" has to hold on the error path
            // too: without this, a caller that catches the error reads the previous batch
            // back through get_trace_results as though it belonged to these seeds.
            self.StartTraces(*points, *times);
            // Raised rather than logged: the C++ side refuses the batch and returns empty,
            // which from Python would look like a tracer that silently did nothing.
            std::string msg = "start_traces needs one start time per point, got " +
                              std::to_string(points->size()) + " points and " +
                              std::to_string(times->size()) + " times";
            throw py::value_error(msg);
          }
          self.StartTraces(*points, *times);
        }, start_traces_doc, py::arg("pts"), py::arg("pt_times"));
  // ---------------------------------------------------------------------------
  // function: start_traces_at_indices
  // ---------------------------------------------------------------------------
  const char* start_traces_at_indices_doc = R"pydoc(
      Begins tracing a batch seeded at grid points or cells.

      The same batch start_traces begins, traced and read back the same way, with one entry
      per index in the order given. A point's seed is the point itself; a cell's is the mean
      of the cell's points, not its area centroid -- where a display drawing one glyph per
      cell puts the glyph.

      A point seed traces only if some cell around it is active, and a cell seed only if the
      cell is: as given by cell activity, or, with point activity, when all of its points
      are. Both loaded time steps have to agree. A seed also needs a field where it lands,
      which the point mean of a concave cell may not have. A seed that does not trace keeps
      its place in the batch with an empty path, exit reason SEED_NOT_TRACEABLE, and an
      XM_NODATA seed magnitude.

      Args:
          indices (iterable): The point or cell index of each seed.

          loc (str): 'points' if indices are point indices, 'cells' if cell indices.

          pt_times (iterable): The starting time of each trace, one per index.

      Raises:
          ValueError: If loc is not 'points' or 'cells', the times are not one per index, or
              an index is not a point or cell of the grid. The batch is refused whole and
              any previous batch is discarded, as start_traces does.
  )pydoc";
  gridtrace.def("start_traces_at_indices", [](xms::XmGridTrace &self, py::iterable indices,
    std::string loc, py::iterable pt_times) {
          boost::shared_ptr<xms::VecInt> idxs = xms::VecIntFromPyIter(indices);
          boost::shared_ptr<xms::VecDbl> times = xms::VecDblFromPyIter(pt_times);
          // Anything but 'points' or 'cells', 'unknown' included, reads as LOC_UNKNOWN, which
          // StartTracesAtIndices refuses.
          const xms::DataLocationEnum loc_e = iLocFromString(loc);
          // Called before any error is raised, for the reason start_traces gives: it clears
          // the previous batch, and that has to happen on the error path too.
          if (self.StartTracesAtIndices(*idxs, loc_e, *times))
            return;
          std::string msg;
          if (loc_e == xms::DataLocationEnum::LOC_UNKNOWN)
            msg = "start_traces_at_indices needs loc 'points' or 'cells', not '" + loc + "'";
          else if (idxs->size() != times->size())
            msg = "start_traces_at_indices needs one start time per index, got " +
                  std::to_string(idxs->size()) + " indices and " +
                  std::to_string(times->size()) + " times";
          else
            msg = "start_traces_at_indices was given an index that is not one of the grid's " +
                  loc;
          throw py::value_error(msg);
        }, start_traces_at_indices_doc, py::arg("indices"), py::arg("loc"),
        py::arg("pt_times"));
  // ---------------------------------------------------------------------------
  // function: continue_traces
  // ---------------------------------------------------------------------------
  const char* continue_traces_doc = R"pydoc(
      Advances every unfinished trace as far as the loaded time steps allow.

      Releases the GIL while tracing, so a caller on a worker thread does not stall the
      interpreter. Tracing tens of thousands of seeds takes long enough for that to matter.

      Returns:
          int: How many traces are waiting on a later time step. Zero means every trace has
          ended for a reason more data cannot change.
  )pydoc";
  gridtrace.def("continue_traces", &xms::XmGridTrace::ContinueTraces,
    continue_traces_doc, py::call_guard<py::gil_scoped_release>());
  // ---------------------------------------------------------------------------
  // function: get_trace_results
  // ---------------------------------------------------------------------------
  const char* get_trace_results_doc = R"pydoc(
      Returns the batch traced so far.

      Valid at any point, complete once continue_traces has returned zero. An entry can hold
      fewer than two points: a seed on the edge of an inactive cell that steps straight into
      it can yield only the seed itself, so callers must not assume one usable polyline per
      seed. Leaving the grid is not such a case: past the boundary there is no field, so the
      trace coasts on in a straight line at the velocity it crossed with, keeping the
      crossing's z, and ends on a budget or waits at the end of the window like any other.

      Every position on the grid has the grid's z at its x and y, the seed's included,
      whatever z the seed was given, interpolated in the same triangle as the field there. A
      cell-located field is triangulated as the fan a display draws the grid with: each cell
      split into triangles around its area centroid, which sits at the mean of the cell's
      point elevations -- or ear cut, where that centroid falls outside the cell. A
      point-located field is triangulated between the grid's own points, so the z comes from
      the points' elevations; across a cell that is not planar, that can differ from the
      drawn fan. When the two loaded time steps are located differently, the earlier one's
      decides.

      Returns:
          tuple: The positions of each trace, the times of each trace, and why each trace
          stopped as an exit_reason_enum. All three are parallel to the seeds passed to
          start_traces or start_traces_at_indices, and each entry's times are parallel to its
          positions.
  )pydoc";
  gridtrace.def("get_trace_results", [](const xms::XmGridTrace &self) -> py::iterable {
          std::vector<xms::VecPt3d> outTraces;
          std::vector<xms::VecDbl> outTimes;
          std::vector<xms::XmGridTraceExitEnum> outReasons;
          self.GetTraceResults(outTraces, outTimes, outReasons);
          py::list traces, times, reasons;
          for (size_t i = 0; i < outTraces.size(); ++i)
          {
            traces.append(xms::PyIterFromVecPt3d(outTraces[i]));
            times.append(xms::PyIterFromVecDbl(outTimes[i]));
            reasons.append(outReasons[i]);
          }
          return py::make_tuple(traces, times, reasons);
        }, get_trace_results_doc);
  // ---------------------------------------------------------------------------
  // function: get_seed_magnitudes
  // ---------------------------------------------------------------------------
  const char* get_seed_magnitudes_doc = R"pydoc(
      Returns the speed of the field at each seed of the batch, when it was released.

      Reports the batch, exactly as get_trace_results does: empty before start_traces or
      start_traces_at_indices and after a refused one, and untouched by trace_point, which
      traces through its own state.

      Recorded when the seed is first evaluated, before the vector multiplier is applied, so
      it describes the field rather than the tracing. Two components -- the tracer is
      two-dimensional and never reads a z velocity -- so this is sqrt(vx*vx + vy*vy).

      A seed the tracer never evaluated reports the XM_NODATA sentinel, a large negative
      value, rather than 0.0. Zero is a legal speed -- a seed in still water measures it,
      whether the trace then stops with ZERO_VELOCITY or holds until the field picks up --
      so the two must not share a value. The sentinel covers every
      unevaluated case alike: not started, waiting for a later time step, not traceable, and
      extraction failed. Which one it was is in get_trace_results' exit reasons.

      Not safe to call while continue_traces runs on another thread: that call releases the
      GIL, and this one reads the batch it is writing.

      Returns:
          Sequence[float]: One speed per seed, parallel to the seeds passed to start_traces
          or start_traces_at_indices, and to everything get_trace_results returns.
  )pydoc";
  gridtrace.def("get_seed_magnitudes", [](const xms::XmGridTrace &self) -> py::iterable {
          xms::VecDbl outMagnitudes;
          self.GetSeedMagnitudes(outMagnitudes);
          return xms::PyIterFromVecDbl(outMagnitudes);
        }, get_seed_magnitudes_doc);
  // ---------------------------------------------------------------------------
  // function: sample_vectors
  // ---------------------------------------------------------------------------
  const char* sample_vectors_doc = R"pydoc(
      Returns the field at each of a set of points that has one, without tracing them.

      The interpolation a trace step already performs -- one point-location search per
      point among the grid's triangles, then the two loaded time steps blended at
      the given time -- for callers that want the field itself rather than a path through
      it.

      The case this exists for is a display that draws a glyph per position on a moving set
      of positions: the field has to be resampled wherever they land, whether or not those
      glyphs go on to follow the flow.

      Only the points that resolved come back, each beside its own vector. A set of
      positions covering a view is mostly outside the grid or over inactive cells, so
      reporting those would hand every caller the same filtering step. Both arrays follow
      the order given, so a caller that does want to know which of its points missed can
      walk its own list and the returned points in step.

      Two time steps must have been added, as tracing requires them. With fewer, both
      arrays come back empty rather than a partial answer.

      Reports the field, not the tracing: the vector multiplier is not applied, matching
      get_seed_magnitudes.

      Releases the GIL while sampling, so a caller on a worker thread does not stall the
      interpreter. One tracer still serves one thread at a time: the point-location search
      writes scratch held on the tracer, so two threads sampling the same tracer race on it,
      and so does a sample running alongside continue_traces. Give each thread its own
      tracer, or serialize the calls.

      Args:
          pts (iterable): The points to sample.

          time (float): The time to sample at, blended between the two loaded steps. A time
              outside them is clamped to the nearer one, which is where a trace given the
              same time comes to rest.

      Returns:
          tuple(numpy.ndarray, numpy.ndarray): The points that had a value, shape (N, 3),
          echoed from the input unchanged; and the field at each, shape (N, 3), parallel to
          them. The vectors' z column is always zero -- the tracer is two-dimensional and
          never reads or writes a z velocity.
  )pydoc";
  gridtrace.def("sample_vectors", [](const xms::XmGridTrace &self, py::iterable pts,
    double time) -> py::tuple {
          boost::shared_ptr<xms::VecPt3d> points = xms::VecPt3dFromPyIter(pts);
          xms::VecPt3d outPts, outVectors;
          {
            // Pure computation over C++ state, as continue_traces is: nothing here
            // touches a Python object while the GIL is released.
            py::gil_scoped_release release;
            self.SampleVectors(*points, time, outPts, outVectors);
          }
          // Two (N, 3) arrays rather than one (N, 6): the caller feeds the positions to a
          // glyph's points and the vectors to its vector array, and splitting a combined
          // array to do that would copy both again on the Python side.
          return py::make_tuple(xms::PyIterFromVecPt3d(outPts),
                                xms::PyIterFromVecPt3d(outVectors));
        }, sample_vectors_doc, py::arg("pts"), py::arg("time"));

    // XmGridTraceExitEnum
    py::enum_<xms::XmGridTraceExitEnum>(m, "exit_reason_enum",
                    "exit_reason_enum why a trace stopped")
        .value("NOT_STARTED", xms::GTEXIT_NOT_STARTED, "No stepping has happened yet.")
        .value("WAITING_FOR_TIME_STEP", xms::GTEXIT_WAITING_FOR_TIME_STEP,
               "Reached the second loaded time step; add a later one to resume.")
        .value("MAX_TRACING_TIME", xms::GTEXIT_MAX_TRACING_TIME,
               "The trace spent its time budget.")
        .value("MAX_TRACING_DISTANCE", xms::GTEXIT_MAX_TRACING_DISTANCE,
               "The trace spent its distance budget.")
        // Named for what it meant before a trace that crosses the grid's boundary coasted on;
        // the name is kept so callers matching on it are not broken.
        .value("LEFT_GRID", xms::GTEXIT_LEFT_GRID,
               "Stepped into an inactive cell; the path stops at its edge. Crossing the grid's "
               "boundary, or the shore of a hole in it, does not end a trace: it coasts on.")
        .value("ZERO_VELOCITY", xms::GTEXIT_ZERO_VELOCITY,
               "The field is still under the particle at both loaded time steps.")
        .value("MIN_DELTA_TIME", xms::GTEXIT_MIN_DELTA_TIME,
               "Subdividing reached the smallest allowed step.")
        .value("SEED_NOT_TRACEABLE", xms::GTEXIT_SEED_NOT_TRACEABLE,
               "The seed has no field there, or its point or cell is inactive.")
        .value("EXTRACTION_FAILED", xms::GTEXIT_EXTRACTION_FAILED, "A field lookup failed.");

    // DataLocationEnum is deliberately NOT registered here. It is xmsextractor's type, and
    // xms.extractor registers it under this same name; pybind11's type registry is
    // process-global, so a second registration of the same C++ type makes whichever module
    // imports second raise "generic_type: type data_location_enum is already registered" --
    // in either order, which made the two wheels mutually exclusive in one process. Nothing
    // needed it: this module's location arguments are strings, converted to the enum as a
    // local in add_grid_scalars_at_time. A caller who does want the type itself finds it at
    // xms.extractor._xmsextractor.extractor.data_location_enum -- the extractor package does
    // not re-export it under its public name either, so there is no tidier spelling to give.
}
