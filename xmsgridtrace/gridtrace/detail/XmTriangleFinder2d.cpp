//------------------------------------------------------------------------------
/// \file
/// \ingroup gridtrace
/// \copyright (C) Copyright Aquaveo 2026. Distributed under FreeBSD License
/// (See accompanying file LICENSE or https://aquaveo.com/bsd/license.txt)
//------------------------------------------------------------------------------

//----- Included files ---------------------------------------------------------

// 1. Precompiled header

// 2. My header
#include <xmsgridtrace/gridtrace/detail/XmTriangleFinder2d.h>

// 3. Standard library headers
#include <algorithm>
#include <cstdint>
#include <unordered_map>
#include <utility>

// 4. External library headers

// 5. Shared headers
#include <xmscore/points/pt.h>
#include <xmsextractor/ugrid/XmUGridTriangulatorBase.h>
#include <xmsgrid/geometry/GmBoostTypes.h>
#include <xmsgrid/geometry/geoms.h>
#include <xmsgrid/ugrid/XmUGrid.h>

// 6. Non-shared headers
#include <xmsgridtrace/gridtrace/detail/XmCellIndex2d.h>

//----- Namespace declaration --------------------------------------------------

namespace xms
{
namespace
{
#ifdef CXX_TEST
/// \brief Count of cells cut into triangles since it was last zeroed.
/// Test-build-only: that only the cells looked at are cut is what the finder is for, and its
/// answers alone cannot show it. Not thread safe.
int64_t g_cellsTriangulated = 0;
/// \brief Adds a_n to the count of cells cut into triangles. Compiles away outside test builds.
#define XMTF_COUNT_CELLS(a_n) (g_cellsTriangulated += (a_n))
#else
/// \brief No-op outside test builds.
#define XMTF_COUNT_CELLS(a_n) ((void)0)
#endif

//----- Constants / Enumerations -----------------------------------------------

/// How far below zero a weight can be for a point that is in no triangle to count as in that
/// one. The value GmTriSearch uses.
const double kWeightTolerance = 1e-6;

//----- Internal functions -----------------------------------------------------

//------------------------------------------------------------------------------
/// \brief Whether a point is in the box around a triangle.
/// \param[in] a_pt The point
/// \param[in] a_corners The triangle's corners
/// \param[in] a_tolerance How far each side of the box is moved out
/// \return true if it is in the box or on its sides
//------------------------------------------------------------------------------
bool iInBoxAround(const Pt3d& a_pt, const std::array<const Pt3d*, 3>& a_corners, double a_tolerance)
{
  const auto x = std::minmax({a_corners[0]->x, a_corners[1]->x, a_corners[2]->x});
  const auto y = std::minmax({a_corners[0]->y, a_corners[1]->y, a_corners[2]->y});
  return a_pt.x >= x.first - a_tolerance && a_pt.x <= x.second + a_tolerance &&
         a_pt.y >= y.first - a_tolerance && a_pt.y <= y.second + a_tolerance;
} // iInBoxAround
//------------------------------------------------------------------------------
/// \brief Whether a triangle covers a point: has it inside, on an edge or at a corner.
/// \param[in] a_pt The point
/// \param[in] a_corners The triangle's corners
/// \return true if it does
//------------------------------------------------------------------------------
bool iCovers(const Pt3d& a_pt, const std::array<const Pt3d*, 3>& a_corners)
{
  GmBstPoly3d triangle;
  boost::geometry::exterior_ring(triangle) = {*a_corners[0], *a_corners[1], *a_corners[2],
                                              *a_corners[0]};
  return boost::geometry::covered_by(a_pt, triangle);
} // iCovers
//------------------------------------------------------------------------------
/// \brief How much each corner of a triangle counts at a point: its barycentric coordinates.
/// \param[in] a_pt The point
/// \param[in] a_corners The triangle's corners
/// \return The weight of each corner
//------------------------------------------------------------------------------
std::array<double, 3> iWeightsAt(const Pt3d& a_pt, const std::array<const Pt3d*, 3>& a_corners)
{
  const Pt3d pt(a_pt.x, a_pt.y, 0);
  const Pt3d corner0(a_corners[0]->x, a_corners[0]->y, 0);
  const Pt3d corner1(a_corners[1]->x, a_corners[1]->y, 0);
  const Pt3d corner2(a_corners[2]->x, a_corners[2]->y, 0);
  const Pt3d up(0, 0, 1);
  Pt3d origin, weights;
  double coefficients[6];
  int direction = 0;
  gmBaryPrepare(&corner0, &corner1, &corner2, &up, &origin, coefficients, &direction, true);
  gmCartToBary(&pt, &origin, coefficients, direction, &weights);
  return {weights.x, weights.y, weights.z};
} // iWeightsAt

} // namespace

////////////////////////////////////////////////////////////////////////////////
/// \class XmTriangleFinder2d::Triangles
/// \brief The triangles of a grid's cells, each cell cut into them the first time it is asked
///        for.
////////////////////////////////////////////////////////////////////////////////
class XmTriangleFinder2d::Triangles : public XmUGridTriangulatorBase
{
public:
  /// \brief One cell's triangles.
  struct Cell
  {
    size_t m_begin = 0; ///< Where its triangles start in m_corners
    size_t m_end = 0;   ///< Where they end
    Pt3d m_centroid;    ///< Its centroid, if its triangles meet there
  };

  //------------------------------------------------------------------------------
  /// \brief Constructor
  /// \param[in] a_ugrid The grid
  /// \param[in] a_dataLoc Where the data to interpolate is
  //------------------------------------------------------------------------------
  Triangles(std::shared_ptr<const XmUGrid> a_ugrid, DataLocationEnum a_dataLoc)
  : m_ugrid(std::move(a_ugrid))
  , m_aroundCentroids(a_dataLoc != DataLocationEnum::LOC_POINTS)
  {
  } // Triangles

  const Cell& OfCell(int a_cellIdx);

  //------------------------------------------------------------------------------
  /// \brief One corner of a triangle.
  /// \param[in] a_corner Where it is in the triangles, from a_cell's m_begin up to its m_end
  /// \return The point: one of the grid's, or past the last of them, the cell's centroid
  //------------------------------------------------------------------------------
  int Corner(size_t a_corner) const { return m_corners[a_corner]; }
  //------------------------------------------------------------------------------
  /// \brief Where a triangle's corner is.
  /// \param[in] a_cell The triangle's cell
  /// \param[in] a_ptIdx The corner
  /// \return Its location
  //------------------------------------------------------------------------------
  const Pt3d& Location(const Cell& a_cell, int a_ptIdx) const
  {
    const VecPt3d& points = m_ugrid->GetLocations();
    return a_ptIdx < static_cast<int>(points.size()) ? points[a_ptIdx] : a_cell.m_centroid;
  } // Location

  //------------------------------------------------------------------------------
  /// \brief Keeps the centroid of the cell being cut into triangles.
  /// \param[in] a_cellIdx The cell
  /// \param[in] a_pt The centroid
  /// \return The point that stands for it
  //------------------------------------------------------------------------------
  int AddCentroidPoint(const int a_cellIdx, const Pt3d& a_pt) override
  {
    m_centroid = a_pt;
    return m_ugrid->GetPointCount() + a_cellIdx;
  } // AddCentroidPoint
  //------------------------------------------------------------------------------
  /// \brief Keeps a triangle of the cell being cut into triangles.
  /// \param[in] a_pt1 The first corner
  /// \param[in] a_pt2 The second
  /// \param[in] a_pt3 The third
  //------------------------------------------------------------------------------
  void AddTriangle(const int /*a_cellIdx*/,
                   const int a_pt1,
                   const int a_pt2,
                   const int a_pt3) override
  {
    m_corners.insert(m_corners.end(), {a_pt1, a_pt2, a_pt3});
  } // AddTriangle
  //------------------------------------------------------------------------------
  /// \brief The points that cells are cut into triangles between.
  /// \return The grid's points
  //------------------------------------------------------------------------------
  const VecPt3d& GetPoints() const override { return m_ugrid->GetLocations(); }

private:
  std::shared_ptr<const XmUGrid> m_ugrid; ///< The grid
  /// Whether a cell's triangles all meet at its centroid, as they do for data on cells, or are
  /// cut from its own points alone
  bool m_aroundCentroids;
  std::unordered_map<int, Cell> m_cells; ///< The cells cut into triangles so far
  VecInt m_corners;                      ///< The corners of their triangles, three for each
  Pt3d m_centroid;                       ///< The centroid of the last cell cut around its own
  VecInt m_cellPoints;                   ///< A cell's points; kept to reuse its memory
}; // XmTriangleFinder2d::Triangles

//------------------------------------------------------------------------------
/// \brief A cell's triangles, which it is cut into now if it has not been already.
///
/// By the same functions, for each kind of data, that XmUGrid2dDataExtractor cuts every cell of
/// a grid with. They log an error for a cell that they cannot cut, or not all the way, as one with
/// points in line along a side. Cut again each time it was asked for, it would log another.
/// \param[in] a_cellIdx The cell, which must be 2D
/// \return Its triangles; the reference is good for as long as this is
//------------------------------------------------------------------------------
const XmTriangleFinder2d::Triangles::Cell& XmTriangleFinder2d::Triangles::OfCell(int a_cellIdx)
{
  const auto found = m_cells.find(a_cellIdx);
  if (found != m_cells.end())
    return found->second;

  XMTF_COUNT_CELLS(1);
  Cell cell;
  cell.m_begin = m_corners.size();
  m_ugrid->GetCellPoints(a_cellIdx, m_cellPoints);
  // A cell that does not have its centroid inside it cannot be cut around it.
  if (!m_aroundCentroids || !GenerateCentroidTriangles(a_cellIdx, m_cellPoints))
    BuildEarcutTriangles(a_cellIdx, m_cellPoints);
  cell.m_end = m_corners.size();
  cell.m_centroid = m_centroid;
  // Kept only once it is cut. A cell that failed to be would pass for one with no triangles.
  return m_cells.emplace(a_cellIdx, cell).first->second;
} // XmTriangleFinder2d::Triangles::OfCell

////////////////////////////////////////////////////////////////////////////////
/// \class XmTriangleFinder2d
/// \brief Finds the triangle of an XmUGrid's 2D cells that a point is in.
///
/// It finds what XmUGrid2dDataExtractor's triangles do, to the last bit of the weights, but cuts
/// only the cells it looks at into triangles rather than all of the grid's. The exception is a
/// point in more than one triangle: on an edge, at a corner, or where cells overlap. This takes
/// the first triangle of the first cell, and that one whichever a tree of all of them has first.
///
/// A trace's next position is mostly in the cell of its last one or in one beside it, but trying
/// those first is no faster than the index, and would leave which triangle is found on an edge
/// to depend on the point before.
///
/// Not thread safe: a search keeps the triangles it makes.
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
/// \brief Constructor
/// \param[in] a_ugrid The grid, whose points must not move after this
/// \param[in] a_index The index of its cells
/// \param[in] a_dataLoc Where the data to interpolate is, which decides how cells are cut: for
///            LOC_POINTS between their own points, and for any other around their centroids
//------------------------------------------------------------------------------
XmTriangleFinder2d::XmTriangleFinder2d(std::shared_ptr<const XmUGrid> a_ugrid,
                                       std::shared_ptr<const XmCellIndex2d> a_index,
                                       DataLocationEnum a_dataLoc)
: m_index(std::move(a_index))
, m_triangles(std::make_unique<Triangles>(std::move(a_ugrid), a_dataLoc))
{
} // XmTriangleFinder2d::XmTriangleFinder2d
//------------------------------------------------------------------------------
/// \brief Destructor. Here, where the class it deletes is defined.
//------------------------------------------------------------------------------
XmTriangleFinder2d::~XmTriangleFinder2d() = default;
//------------------------------------------------------------------------------
/// \brief Finds the triangle a point is in.
/// \param[in] a_pt The point; its z does not matter
/// \param[in] a_cellActive Which cells to look in, one flag for each of the grid's
/// \param[out] a_place Where the point is, if it is in a triangle of an active cell
/// \return false if it is not
//------------------------------------------------------------------------------
bool XmTriangleFinder2d::Find(const Pt3d& a_pt,
                              const std::vector<char>& a_cellActive,
                              XmTrianglePlace& a_place)
{
  m_index->CellsAtPoint(a_pt, m_nearCells);
  // The second time around is for a point that rounding put just outside every triangle.
  for (const bool exactly : {true, false})
  {
    for (const int cellIdx : m_nearCells)
    {
      if (a_cellActive[cellIdx] && FindInCell(cellIdx, a_pt, exactly, a_place))
        return true;
    }
  }
  return false;
} // XmTriangleFinder2d::Find
//------------------------------------------------------------------------------
/// \brief Adds a cell's triangles to a list of them.
/// \param[in] a_cellIdx The cell, which must be 2D
/// \param[in,out] a_corners The points at the triangles' corners, three for each, numbered as in
///                XmTrianglePlace. Nothing is added for a cell too flat to have any.
//------------------------------------------------------------------------------
void XmTriangleFinder2d::AddTriangles(int a_cellIdx, VecInt& a_corners)
{
  const Triangles::Cell& cell = m_triangles->OfCell(a_cellIdx);
  for (size_t corner = cell.m_begin; corner < cell.m_end; ++corner)
    a_corners.push_back(m_triangles->Corner(corner));
} // XmTriangleFinder2d::AddTriangles
//------------------------------------------------------------------------------
/// \brief Finds the triangle of one cell that a point is in.
/// \param[in] a_cellIdx The cell
/// \param[in] a_pt The point
/// \param[in] a_exactly Whether the triangle has to cover the point, or only all but cover it
/// \param[out] a_place Where the point is, if it is in one of the cell's triangles
/// \return false if it is not
//------------------------------------------------------------------------------
bool XmTriangleFinder2d::FindInCell(int a_cellIdx,
                                    const Pt3d& a_pt,
                                    bool a_exactly,
                                    XmTrianglePlace& a_place)
{
  const Triangles::Cell& cell = m_triangles->OfCell(a_cellIdx);
  for (size_t corner = cell.m_begin; corner < cell.m_end; corner += 3)
  {
    const std::array<int, 3> ptIdxs = {m_triangles->Corner(corner), m_triangles->Corner(corner + 1),
                                       m_triangles->Corner(corner + 2)};
    const std::array<const Pt3d*, 3> corners = {&m_triangles->Location(cell, ptIdxs[0]),
                                                &m_triangles->Location(cell, ptIdxs[1]),
                                                &m_triangles->Location(cell, ptIdxs[2])};
    if (!iInBoxAround(a_pt, corners, m_index->BoxTolerance()))
      continue;
    if (a_exactly && !iCovers(a_pt, corners))
      continue;
    const std::array<double, 3> weights = iWeightsAt(a_pt, corners);
    if (!a_exactly && !(weights[0] >= -kWeightTolerance && weights[1] >= -kWeightTolerance &&
                        weights[2] >= -kWeightTolerance))
      continue;

    a_place.m_cellIdx = a_cellIdx;
    a_place.m_ptIdxs = ptIdxs;
    a_place.m_weights = weights;
    a_place.m_z =
      corners[0]->z * weights[0] + corners[1]->z * weights[1] + corners[2]->z * weights[2];
    return true;
  }
  return false;
} // XmTriangleFinder2d::FindInCell

} // namespace xms

#ifdef CXX_TEST
////////////////////////////////////////////////////////////////////////////////
// UNIT TESTS
////////////////////////////////////////////////////////////////////////////////

#include <xmsgridtrace/gridtrace/detail/XmTriangleFinder2d.t.h>

#include <cmath>
#include <iomanip>
#include <limits>
#include <random>
#include <sstream>
#include <string>

#include <xmscore/misc/DynBitset.h>
#include <xmscore/testing/TestTools.h>
#include <xmsextractor/ugrid/XmUGridTriangles2d.h>

//----- Namespace declaration --------------------------------------------------

using namespace xms;

namespace
{
/// Both ways that cells are cut into triangles.
const DataLocationEnum kDataLocs[] = {DataLocationEnum::LOC_POINTS, DataLocationEnum::LOC_CELLS};

//------------------------------------------------------------------------------
/// \brief Names a data location, for a failure in a loop to say which it was for.
/// \param[in] a_dataLoc One of kDataLocs
/// \return Its name
//------------------------------------------------------------------------------
std::string iName(DataLocationEnum a_dataLoc)
{
  return a_dataLoc == DataLocationEnum::LOC_POINTS ? "data on points" : "data on cells";
} // iName
//------------------------------------------------------------------------------
/// \brief Names a point, for a failure in a loop to say which it was at.
/// \param[in] a_pt The point
/// \return Its x and y, to every digit
//------------------------------------------------------------------------------
std::string iName(const Pt3d& a_pt)
{
  std::ostringstream name;
  name << std::setprecision(17) << " (" << a_pt.x << ", " << a_pt.y << ")";
  return name.str();
} // iName
//------------------------------------------------------------------------------
/// \brief A finder with an index of its own.
/// \param[in] a_ugrid The grid
/// \param[in] a_dataLoc Where the data to interpolate is
/// \return The finder
//------------------------------------------------------------------------------
std::unique_ptr<XmTriangleFinder2d> iFinder(std::shared_ptr<const XmUGrid> a_ugrid,
                                            DataLocationEnum a_dataLoc)
{
  auto index = std::make_shared<const XmCellIndex2d>(a_ugrid);
  return std::make_unique<XmTriangleFinder2d>(a_ugrid, index, a_dataLoc);
} // iFinder
//------------------------------------------------------------------------------
/// \brief The unit square cut into two triangles by the diagonal from the origin.
/// \return The grid: cell 0 is below the diagonal and cell 1 above it
//------------------------------------------------------------------------------
std::shared_ptr<XmUGrid> iTwoTriangles()
{
  const VecPt3d points = {{0, 0, 0}, {1, 0, 0}, {1, 1, 0}, {0, 1, 0}};
  return XmUGrid::New(points, {XMU_TRIANGLE, 3, 0, 1, 2, XMU_TRIANGLE, 3, 2, 3, 0});
} // iTwoTriangles
//------------------------------------------------------------------------------
/// \brief A grid with every kind of 2D cell, at random, with holes, and a line.
///
/// Distorted, and with darts: four sided cells with a corner pushed in so far that their
/// centroid is outside them, which are not cut into triangles around it. No triangles overlap.
/// \param[in] a_origin Where its corner is
/// \param[in] a_side How many cells it has a side, about
/// \return The grid
//------------------------------------------------------------------------------
std::shared_ptr<XmUGrid> iMixedGrid(const Pt3d& a_origin, int a_side)
{
  std::mt19937 random(3);
  std::uniform_real_distribution<double> unit(0, 1);
  VecPt3d points;
  for (int row = 0; row <= a_side; ++row)
  {
    for (int column = 0; column <= a_side; ++column)
      points.push_back(a_origin +
                       Pt3d(column + .3 * unit(random), row + .3 * unit(random), 5 * unit(random)));
  }
  VecInt cells = {XMU_LINE, 2, 0, a_side};
  for (int row = 0; row < a_side; ++row)
  {
    for (int column = 0; column < a_side; ++column)
    {
      const int sw = row * (a_side + 1) + column;
      const int se = sw + 1, nw = sw + a_side + 1, ne = nw + 1;
      const double kind = unit(random);
      if (kind < .1)
        continue; // a hole
      if (kind < .3)
        cells.insert(cells.end(), {XMU_QUAD, 4, sw, se, ne, nw});
      else if (kind < .5)
        cells.insert(cells.end(), {XMU_PIXEL, 4, sw, se, nw, ne});
      else if (kind < .7)
        cells.insert(cells.end(), {XMU_TRIANGLE, 3, sw, se, ne, XMU_TRIANGLE, 3, sw, ne, nw});
      else
      {
        const int inner = static_cast<int>(points.size());
        points.push_back(points[sw] * .9 + points[ne] * .1);
        cells.insert(cells.end(), {XMU_POLYGON, 4, sw, se, inner, nw});
        cells.insert(cells.end(), {XMU_POLYGON, 4, inner, se, ne, nw});
      }
    }
  }
  return XmUGrid::New(points, cells);
} // iMixedGrid

} // namespace

////////////////////////////////////////////////////////////////////////////////
/// \class XmTriangleFinder2dUnitTests
/// \brief Tests for XmTriangleFinder2d.
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
/// \brief The place found is the one that the triangles of the whole grid give.
///
/// XmUGrid2dDataExtractor is what the tracer used to look the field up with, and stands here
/// as the reference. Where a point is in one triangle, the cell, the corners and their weights
/// have to be the same, to the last bit. On an edge or at a corner either may take any triangle
/// that touches it.
//------------------------------------------------------------------------------
void XmTriangleFinder2dUnitTests::testFindsWhatTheWholeGridsTrianglesDo()
{
  const int side = 25;
  for (const Pt3d& origin : {Pt3d(0, 0, 0), Pt3d(500000, 4000000, 0)})
  {
    std::shared_ptr<XmUGrid> ugrid = iMixedGrid(origin, side);
    const VecPt3d& points = ugrid->GetLocations();
    const int pointCount = ugrid->GetPointCount(), cellCount = ugrid->GetCellCount();
    std::mt19937 random(17);
    std::uniform_real_distribution<double> unit(0, 1);
    DynBitset activity(cellCount);
    std::vector<char> cellActive(cellCount);
    for (int cellIdx = 0; cellIdx < cellCount; ++cellIdx)
      activity[cellIdx] = cellActive[cellIdx] = unit(random) < .85;

    for (const DataLocationEnum dataLoc : kDataLocs)
    {
      BSHP<XmUGrid2dDataExtractor> whole = XmUGrid2dDataExtractor::New(ugrid);
      if (dataLoc == DataLocationEnum::LOC_POINTS)
        whole->SetGridPointScalars(VecFlt(pointCount), activity, DataLocationEnum::LOC_CELLS);
      else
        whole->SetGridCellScalars(VecFlt(cellCount), activity, DataLocationEnum::LOC_CELLS);
      XmUGridTriangles2d& triangles = *whole->GetUGridTriangles();
      std::unique_ptr<XmTriangleFinder2d> finder = iFinder(ugrid, dataLoc);

      const std::string grid = iName(dataLoc) + ", grid at" + iName(origin);
      int found = 0, missed = 0, elsewhere = 0;
      auto check = [&](const Pt3d& a_pt, bool a_onEdge) {
        const std::string where = grid + ", point" + iName(a_pt);
        VecInt idxs;
        VecDbl weights;
        const int cellIdx = triangles.GetIntersectedCell(a_pt, idxs, weights);
        XmTrianglePlace place;
        const bool isFound = finder->Find(a_pt, cellActive, place);
        TSM_ASSERT_EQUALS(where, cellIdx >= 0, isFound);
        if (cellIdx < 0 || !isFound)
        {
          ++missed;
          return;
        }
        ++found;
        TSM_ASSERT(where, cellActive[place.m_cellIdx]);
        VecInt placeIdxs(place.m_ptIdxs.begin(), place.m_ptIdxs.end());
        for (int& ptIdx : placeIdxs)
        {
          // Its centroids are numbered in the order they were made, not by cell.
          if (ptIdx >= pointCount)
            ptIdx = triangles.GetCellCentroid(ptIdx - pointCount);
        }
        const VecPt3d& corners = triangles.GetPoints();
        if (cellIdx == place.m_cellIdx && idxs == placeIdxs)
        {
          double z = 0;
          for (int i = 0; i < 3; ++i)
          {
            TSM_ASSERT_EQUALS(where, weights[i], place.m_weights[i]);
            z += corners[idxs[i]].z * weights[i];
          }
          // Not to the last bit: this sum is the test's own. Where a compiler merges multiplies
          // into adds, as Clang does for ARM, it need not round as the finder's does.
          TSM_ASSERT_DELTA(where, z, place.m_z, 1e-12);
          return;
        }
        ++elsewhere;
        TSM_ASSERT(where, a_onEdge);
        const double onEdge = 1e-7; // of 1; a coordinate of 4e6 is good to 5e-10
        TSM_ASSERT_DELTA(where, 0, *std::min_element(weights.begin(), weights.end()), onEdge);
        TSM_ASSERT_DELTA(where, 0,
                         *std::min_element(place.m_weights.begin(), place.m_weights.end()), onEdge);
      };

      for (int i = 0; i < 20000; ++i)
        check(origin + Pt3d((side + 2) * unit(random) - 1, (side + 2) * unit(random) - 1, 9),
              false);
      TSM_ASSERT_EQUALS(grid, 0, elsewhere);
      for (int i = 0; i < 2000; ++i)
      {
        const VecInt cellPoints = ugrid->GetCellPoints(static_cast<int>(unit(random) * cellCount));
        const Pt3d &corner0 = points[cellPoints[0]], &corner1 = points[cellPoints[1]];
        const double along = unit(random);
        check(corner0, true);
        check(corner0 * along + corner1 * (1 - along), true);
      }
      // Enough of each for the comparison to mean something.
      TSM_ASSERT(grid, found > 10000);
      TSM_ASSERT(grid, missed > 1000);
    }
  }
} // XmTriangleFinder2dUnitTests::testFindsWhatTheWholeGridsTrianglesDo
//------------------------------------------------------------------------------
/// \brief A cell is cut into triangles when a point is first looked for in it, and not again.
//------------------------------------------------------------------------------
void XmTriangleFinder2dUnitTests::testOnlyCellsLookedAtAreCutIntoTriangles()
{
  const int side = 100;
  VecPt3d points;
  VecInt cells;
  for (int row = 0; row <= side; ++row)
  {
    for (int column = 0; column <= side; ++column)
    {
      const int pt = static_cast<int>(points.size());
      points.push_back(Pt3d(column, row, 0));
      if (row > 0 && column > 0)
        cells.insert(cells.end(), {XMU_QUAD, 4, pt - side - 2, pt - side - 1, pt, pt - 1});
    }
  }
  std::shared_ptr<XmUGrid> ugrid = XmUGrid::New(points, cells);
  std::vector<char> cellActive(ugrid->GetCellCount(), true);
  cellActive[3] = false;
  for (const DataLocationEnum dataLoc : kDataLocs)
  {
    std::unique_ptr<XmTriangleFinder2d> finder = iFinder(ugrid, dataLoc);
    XmTrianglePlace place;
    g_cellsTriangulated = 0;
    // Back and forth through the first five cells, of which the fourth is not active.
    for (const double x : {.1, .5, .9, 1.5, 2.5, 3.5, 4.5, 2.2, 1.1, .3})
      TSM_ASSERT_EQUALS(iName(dataLoc), x != 3.5, finder->Find({x, .4, 0}, cellActive, place));
    TSM_ASSERT_EQUALS(iName(dataLoc), int64_t(4), g_cellsTriangulated);
    TSM_ASSERT(iName(dataLoc), !finder->Find({-5, .4, 0}, cellActive, place));
    TSM_ASSERT_EQUALS(iName(dataLoc), int64_t(4), g_cellsTriangulated);
  }
} // XmTriangleFinder2dUnitTests::testOnlyCellsLookedAtAreCutIntoTriangles
//------------------------------------------------------------------------------
/// \brief The triangles added for a cell are the ones that points are found in, and a cell that has
///        been cut into them for either is not cut again for the other.
//------------------------------------------------------------------------------
void XmTriangleFinder2dUnitTests::testAddsTheTrianglesThatPointsAreFoundIn()
{
  const VecPt3d points = {{0, 0, 0}, {1, 0, 0}, {2, 0, 0}, {0, 1, 0}, {1, 1, 0}, {2, 1, 0}};
  std::shared_ptr<XmUGrid> ugrid =
    XmUGrid::New(points, {XMU_QUAD, 4, 0, 1, 4, 3, XMU_QUAD, 4, 1, 2, 5, 4});
  const std::vector<char> bothActive = {true, true};
  for (const DataLocationEnum dataLoc : kDataLocs)
  {
    const std::string which = iName(dataLoc);
    std::unique_ptr<XmTriangleFinder2d> finder = iFinder(ugrid, dataLoc);
    XmTrianglePlace place;
    g_cellsTriangulated = 0;
    TSM_ASSERT(which, finder->Find({.5, .25, 0}, bothActive, place));
    const size_t cornerCount = dataLoc == DataLocationEnum::LOC_POINTS ? 6 : 12;
    VecInt corners = {-1}; // which is to be left there
    finder->AddTriangles(0, corners);
    TSM_ASSERT_EQUALS(which, 1 + cornerCount, corners.size());
    TSM_ASSERT_EQUALS(which, -1, corners[0]);
    TSM_ASSERT_EQUALS(which, int64_t(1), g_cellsTriangulated);

    corners.clear();
    finder->AddTriangles(1, corners);
    TSM_ASSERT_EQUALS(which, cornerCount, corners.size());
    TSM_ASSERT_EQUALS(which, int64_t(2), g_cellsTriangulated);
    TSM_ASSERT(which, finder->Find({1.5, .25, 0}, bothActive, place));
    TSM_ASSERT_EQUALS(which, int64_t(2), g_cellsTriangulated);
    bool isAmongThem = false;
    for (size_t i = 0; i + 2 < corners.size(); i += 3)
    {
      const std::array<int, 3> triangle = {corners[i], corners[i + 1], corners[i + 2]};
      isAmongThem = isAmongThem || triangle == place.m_ptIdxs;
    }
    TSM_ASSERT(which, isAmongThem);
  }
} // XmTriangleFinder2dUnitTests::testAddsTheTrianglesThatPointsAreFoundIn
//------------------------------------------------------------------------------
/// \brief On an edge between cells the first active one is taken, whichever the last point was in.
//------------------------------------------------------------------------------
void XmTriangleFinder2dUnitTests::testPointOnASharedEdgeIsInTheFirstActiveCell()
{
  std::unique_ptr<XmTriangleFinder2d> finder =
    iFinder(iTwoTriangles(), DataLocationEnum::LOC_POINTS);
  const std::vector<char> bothActive = {true, true};
  const Pt3d inCell[] = {{.75, .25, 0}, {.25, .75, 0}};
  const Pt3d onEdge(.5, .5, 0);
  XmTrianglePlace place;
  for (const int cellIdx : {0, 1, 0})
  {
    TS_ASSERT(finder->Find(inCell[cellIdx], bothActive, place));
    TS_ASSERT_EQUALS(cellIdx, place.m_cellIdx);
    TS_ASSERT(finder->Find(onEdge, bothActive, place));
    TS_ASSERT_EQUALS(0, place.m_cellIdx);
  }
  TS_ASSERT(finder->Find(onEdge, {false, true}, place));
  TS_ASSERT_EQUALS(1, place.m_cellIdx);
} // XmTriangleFinder2dUnitTests::testPointOnASharedEdgeIsInTheFirstActiveCell
//------------------------------------------------------------------------------
/// \brief A point close enough to a cell to count as in it is in the cell that covers it, even
///        if the other comes first.
//------------------------------------------------------------------------------
void XmTriangleFinder2dUnitTests::testCellThatCoversAPointIsTakenOverOneThatAlmostDoes()
{
  std::unique_ptr<XmTriangleFinder2d> finder =
    iFinder(iTwoTriangles(), DataLocationEnum::LOC_POINTS);
  const std::vector<char> bothActive = {true, true};
  const Pt3d justAbove(.5, .5 + 1e-7, 0);
  XmTrianglePlace place;
  TS_ASSERT(finder->Find(justAbove, bothActive, place));
  TS_ASSERT_EQUALS(1, place.m_cellIdx);

  // With no other cell to be in, close is enough.
  TS_ASSERT(finder->Find(justAbove, {true, false}, place));
  TS_ASSERT_EQUALS(0, place.m_cellIdx);
  TS_ASSERT_LESS_THAN(*std::min_element(place.m_weights.begin(), place.m_weights.end()), 0);
  TS_ASSERT(!finder->Find({.5, .5 + 1e-5, 0}, {true, false}, place));
} // XmTriangleFinder2dUnitTests::testCellThatCoversAPointIsTakenOverOneThatAlmostDoes
//------------------------------------------------------------------------------
/// \brief A point past the grid's edge by no more than rounding is found, and one farther out
///        is not.
//------------------------------------------------------------------------------
void XmTriangleFinder2dUnitTests::testPointJustPastTheGridIsFound()
{
  std::unique_ptr<XmTriangleFinder2d> finder =
    iFinder(iTwoTriangles(), DataLocationEnum::LOC_POINTS);
  const std::vector<char> bothActive = {true, true};
  XmTrianglePlace place;
  // The tolerance is a billionth of the diagonal, 1.4.
  TS_ASSERT(finder->Find({1 + 1e-9, .5, 0}, bothActive, place));
  TS_ASSERT_EQUALS(0, place.m_cellIdx);
  TS_ASSERT(!finder->Find({1 + 2e-9, .5, 0}, bothActive, place));
} // XmTriangleFinder2dUnitTests::testPointJustPastTheGridIsFound
//------------------------------------------------------------------------------
/// \brief For data on cells, a cell's centroid is its triangles' last corner, numbered past the
///        grid's points.
//------------------------------------------------------------------------------
void XmTriangleFinder2dUnitTests::testCentroidIsThePointPastTheGrids()
{
  const VecPt3d points = {{0, 0, 0}, {1, 0, 0}, {2, 0, 0}, {0, 1, 4}, {1, 1, 4}, {2, 1, 4}};
  std::shared_ptr<XmUGrid> ugrid =
    XmUGrid::New(points, {XMU_QUAD, 4, 0, 1, 4, 3, XMU_QUAD, 4, 1, 2, 5, 4});
  std::unique_ptr<XmTriangleFinder2d> finder = iFinder(ugrid, DataLocationEnum::LOC_CELLS);
  XmTrianglePlace place;
  TS_ASSERT(finder->Find({1.5, .25, 0}, {true, true}, place));
  TS_ASSERT_EQUALS(1, place.m_cellIdx);
  const std::array<int, 3> expected = {1, 2, 6 + 1};
  TS_ASSERT_EQUALS(expected, place.m_ptIdxs);
  TS_ASSERT_DELTA(.25, place.m_weights[0], 1e-12);
  TS_ASSERT_DELTA(.25, place.m_weights[1], 1e-12);
  TS_ASSERT_DELTA(.5, place.m_weights[2], 1e-12);
  TS_ASSERT_DELTA(1, place.m_z, 1e-12); // half way up to the centroid, at 2
} // XmTriangleFinder2dUnitTests::testCentroidIsThePointPastTheGrids
//------------------------------------------------------------------------------
/// \brief Coordinates that are not numbers are in no triangle, before or after one is found.
//------------------------------------------------------------------------------
void XmTriangleFinder2dUnitTests::testNotANumberIsNotFound()
{
  std::unique_ptr<XmTriangleFinder2d> finder =
    iFinder(iTwoTriangles(), DataLocationEnum::LOC_POINTS);
  const std::vector<char> bothActive = {true, true};
  const double nan = std::numeric_limits<double>::quiet_NaN();
  const double infinity = std::numeric_limits<double>::infinity();
  XmTrianglePlace place;
  for (int i = 0; i < 2; ++i)
  {
    TS_ASSERT(!finder->Find({nan, .5, 0}, bothActive, place));
    TS_ASSERT(!finder->Find({.5, nan, 0}, bothActive, place));
    TS_ASSERT(!finder->Find({infinity, .5, 0}, bothActive, place));
    TS_ASSERT(finder->Find({.75, .25, 0}, bothActive, place));
  }
} // XmTriangleFinder2dUnitTests::testNotANumberIsNotFound

#endif
