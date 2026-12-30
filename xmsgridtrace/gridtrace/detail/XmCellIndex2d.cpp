//------------------------------------------------------------------------------
/// \file
/// \ingroup gridtrace
/// \copyright (C) Copyright Aquaveo 2026. Distributed under FreeBSD License
/// (See accompanying file LICENSE or https://aquaveo.com/bsd/license.txt)
//------------------------------------------------------------------------------

//----- Included files ---------------------------------------------------------

// 1. Precompiled header

// 2. My header
#include <xmsgridtrace/gridtrace/detail/XmCellIndex2d.h>

// 3. Standard library headers
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <limits>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>

// 4. External library headers

// 5. Shared headers
#include <xmscore/points/pt.h>
#include <xmsextractor/ugrid/XmUGridTriangulatorBase.h>
#include <xmsgrid/ugrid/XmUGrid.h>

// 6. Non-shared headers

//----- Namespace declaration --------------------------------------------------

namespace xms
{
namespace
{
#ifdef CXX_TEST
/// \brief Count of cell boxes looked at to answer questions since it was last zeroed.
/// Test-build-only: how few cells an answer looks at is what the index is for, and the
/// answers alone cannot show it. Not thread safe.
int64_t g_cellsLookedAt = 0;
/// \brief Adds a_n to the count of cells looked at. Compiles away outside test builds.
#define XMCI_COUNT_CELLS(a_n) (g_cellsLookedAt += (a_n))
/// \brief Count of cells cut into triangles since it was last zeroed. Test-build-only, as above:
/// an index that cuts every cell costs what it is here to save.
int64_t g_cellsCut = 0;
/// \brief Adds one to the count of cells cut. Compiles away outside test builds.
#define XMCI_COUNT_CUT_CELL() (++g_cellsCut)
#else
/// \brief No-op outside test builds.
#define XMCI_COUNT_CELLS(a_n) ((void)0)
/// \brief No-op outside test builds.
#define XMCI_COUNT_CUT_CELL() ((void)0)
#endif

//----- Constants / Enumerations -----------------------------------------------

/// Cells a bin is sized to hold were the cells spread evenly. Smaller bins look at fewer cells
/// but list each cell more often, which costs memory and time to build.
const double kCellsPerBin = 4;
/// Entries allowed for each cell. Cells much longer than they are wide, or that overlap, can
/// each touch a great many bins; the bins are doubled in size until they fit in this.
const int64_t kMaxEntriesPerCell = 8;
/// Cells past which a bin is given finer bins of its own.
const int64_t kCrowdedBin = 64;
/// Entries allowed in the crowded bins for each cell, for them to be given finer bins. More
/// means the cells overlap, and finer bins would only repeat the same long lists. It bounds what
/// nesting can cost: each depth lists at most this many times the cells that the last one did.
const int64_t kMaxCrowdedEntriesPerCell = 2;
/// How deep bins are nested. Cells that all meet at one point crowd whatever bin it is in.
const int kMaxDepth = 5;
/// What the diagonal of the grid's points is divided by for how far each side of a cell's box is
/// moved out. GmTriSearch does the same for its triangles' boxes, so a point on an edge finds the
/// cells on both sides of it here as it does there.
const double kBoxToleranceDivisor = 1e9;
/// What the same diagonal is multiplied by for how near a segment a cell's box counts as on it.
/// GmMultiPolyIntersector does so for its polygons' boxes with the diagonal of only the points they
/// use. That is never longer, so no cell it would find is missed here.
const double kSegmentPadFactor = 1e-5;

//----- Structs / Classes ------------------------------------------------------

////////////////////////////////////////////////////////////////////////////////
/// \brief A box in plan view.
struct Box
{
  double m_minX = std::numeric_limits<double>::max();    ///< West side
  double m_minY = std::numeric_limits<double>::max();    ///< South side
  double m_maxX = std::numeric_limits<double>::lowest(); ///< East side
  double m_maxY = std::numeric_limits<double>::lowest(); ///< North side

  //------------------------------------------------------------------------------
  /// \brief Grows the box to hold a point.
  /// \param[in] a_x The point's x
  /// \param[in] a_y The point's y
  //------------------------------------------------------------------------------
  void Add(double a_x, double a_y)
  {
    m_minX = std::min(m_minX, a_x);
    m_minY = std::min(m_minY, a_y);
    m_maxX = std::max(m_maxX, a_x);
    m_maxY = std::max(m_maxY, a_y);
  } // Add
  //------------------------------------------------------------------------------
  /// \brief Grows the box to hold a 2D cell.
  /// \param[in] a_points The grid's points
  /// \param[in] a_cell Where the cell starts in the grid's cell stream, where a 2D cell of any type
  ///            is its type, its number of points, and its points
  //------------------------------------------------------------------------------
  void AddCell(const VecPt3d& a_points, const int* a_cell)
  {
    const int pointCount = a_cell[1];
    for (int i = 0; i < pointCount; ++i)
    {
      const Pt3d& pt = a_points[a_cell[2 + i]];
      Add(pt.x, pt.y);
    }
  } // AddCell
  //------------------------------------------------------------------------------
  /// \brief Moves every side of the box out.
  /// \param[in] a_distance How far
  //------------------------------------------------------------------------------
  void Expand(double a_distance)
  {
    m_minX -= a_distance;
    m_minY -= a_distance;
    m_maxX += a_distance;
    m_maxY += a_distance;
  } // Expand
  //------------------------------------------------------------------------------
  /// \brief Whether a point is in the box or on its sides.
  /// \param[in] a_pt The point
  /// \return true if it is
  //------------------------------------------------------------------------------
  bool Contains(const Pt3d& a_pt) const
  {
    return a_pt.x >= m_minX && a_pt.x <= m_maxX && a_pt.y >= m_minY && a_pt.y <= m_maxY;
  } // Contains
  //------------------------------------------------------------------------------
  /// \brief How far across the box is, whichever way is the shorter.
  /// \return The distance
  //------------------------------------------------------------------------------
  double Width() const { return std::min(m_maxX - m_minX, m_maxY - m_minY); }
}; // Box

//----- Internal functions -----------------------------------------------------

//------------------------------------------------------------------------------
/// \brief Narrows the part of a segment that lies between two sides of a box.
/// \param[in] a_start The segment's start, along the axis the sides are on
/// \param[in] a_length The segment's length along that axis; negative when it runs down it
/// \param[in] a_min The low side
/// \param[in] a_max The high side
/// \param[in,out] a_from Where the part starts, as a fraction of the segment
/// \param[in,out] a_to Where the part ends
/// \return false if none of the segment is left
//------------------------------------------------------------------------------
bool iClipToSides(double a_start,
                  double a_length,
                  double a_min,
                  double a_max,
                  double& a_from,
                  double& a_to)
{
  if (a_length == 0)
    return a_start >= a_min && a_start <= a_max;
  const double atMin = (a_min - a_start) / a_length;
  const double atMax = (a_max - a_start) / a_length;
  a_from = std::max(a_from, std::min(atMin, atMax));
  a_to = std::min(a_to, std::max(atMin, atMax));
  return a_from <= a_to;
} // iClipToSides
//------------------------------------------------------------------------------
/// \brief Whether a segment touches a box.
/// \param[in] a_pt0 The segment's start
/// \param[in] a_pt1 The segment's end
/// \param[in] a_box The box
/// \return true if any of the segment is in the box or on its sides
//------------------------------------------------------------------------------
bool iSegmentTouchesBox(const Pt3d& a_pt0, const Pt3d& a_pt1, const Box& a_box)
{
  double from = 0, to = 1;
  return iClipToSides(a_pt0.x, a_pt1.x - a_pt0.x, a_box.m_minX, a_box.m_maxX, from, to) &&
         iClipToSides(a_pt0.y, a_pt1.y - a_pt0.y, a_box.m_minY, a_box.m_maxY, from, to);
} // iSegmentTouchesBox
//------------------------------------------------------------------------------
/// \brief The bin along one axis that a coordinate falls in.
/// \param[in] a_binsIn How many bins the coordinate is in from the first bin's low side
/// \param[in] a_count The number of bins
/// \return The bin; the nearest one for a coordinate outside them all, and the first for NaN
//------------------------------------------------------------------------------
int iBinAlongAxis(double a_binsIn, int a_count)
{
  if (!(a_binsIn > 0))
    return 0;
  return a_binsIn < a_count ? static_cast<int>(a_binsIn) : a_count - 1;
} // iBinAlongAxis

//------------------------------------------------------------------------------
/// \brief How close together the closest three of four numbers are.
///
/// Every quad of a grid is asked about twice, and sorting them took most of the time.
/// \param[in] a_0 A number
/// \param[in] a_1 Another
/// \param[in] a_2 Another
/// \param[in] a_3 Another
/// \return The difference between the least and greatest of the three
//------------------------------------------------------------------------------
double iTightestThreeOfFour(double a_0, double a_1, double a_2, double a_3)
{
  const double low01 = std::min(a_0, a_1);
  const double high01 = std::max(a_0, a_1);
  const double low23 = std::min(a_2, a_3);
  const double high23 = std::max(a_2, a_3);
  const double middle0 = std::max(low01, low23); // the second and third, one way around or other
  const double middle1 = std::min(high01, high23);
  return std::min(std::max(middle0, middle1) - std::min(low01, low23),
                  std::max(high01, high23) - std::min(middle0, middle1));
} // iTightestThreeOfFour

////////////////////////////////////////////////////////////////////////////////
/// \class CellTriangles
/// \brief Measures the triangles that a cell is cut into between its own points.
///
/// A triangle's width here is the lesser of its extents in x and in y.
////////////////////////////////////////////////////////////////////////////////
class CellTriangles : public XmUGridTriangulatorBase
{
public:
  //------------------------------------------------------------------------------
  /// \brief Constructor
  /// \param[in] a_ugrid The grid, which must outlive this
  //------------------------------------------------------------------------------
  explicit CellTriangles(const XmUGrid& a_ugrid)
  : m_ugrid(a_ugrid)
  , m_points(a_ugrid.GetLocations())
  , m_cellstream(a_ugrid.GetCellstream())
  {
  } // CellTriangles
  //------------------------------------------------------------------------------
  /// \brief Whether a cell could be cut into a triangle narrower than some width, without cutting
  /// it.
  /// \param[in] a_cellIdx The cell, which must be 2D
  /// \param[in] a_width The width
  /// \return False only if no three of the cell's points are in so narrow a strip, in x or in y
  //------------------------------------------------------------------------------
  bool CouldBeNarrower(int a_cellIdx, double a_width)
  {
    const int* cell = &m_cellstream[m_ugrid.GetCellCellstreamIndex(a_cellIdx)];
    const int pointCount = cell[1];
    // The cells that most grids are made of go without the sort that others need.
    if (pointCount == 3)
    {
      Box box;
      box.AddCell(m_points, cell);
      return box.Width() < a_width;
    }
    if (pointCount == 4)
    {
      const Pt3d& pt0 = m_points[cell[2]];
      const Pt3d& pt1 = m_points[cell[3]];
      const Pt3d& pt2 = m_points[cell[4]];
      const Pt3d& pt3 = m_points[cell[5]];
      return iTightestThreeOfFour(pt0.x, pt1.x, pt2.x, pt3.x) < a_width ||
             iTightestThreeOfFour(pt0.y, pt1.y, pt2.y, pt3.y) < a_width;
    }
    for (double Pt3d::* axis : {&Pt3d::x, &Pt3d::y})
    {
      m_coordinates.clear();
      for (int i = 0; i < pointCount; ++i)
      {
        const double coordinate = m_points[cell[2 + i]].*axis;
        if (!std::isnan(coordinate)) // which has no place in an order
          m_coordinates.push_back(coordinate);
      }
      std::sort(m_coordinates.begin(), m_coordinates.end());
      for (size_t i = 2; i < m_coordinates.size(); ++i)
      {
        if (m_coordinates[i] - m_coordinates[i - 2] < a_width)
          return true;
      }
    }
    return false;
  } // CouldBeNarrower
  //------------------------------------------------------------------------------
  /// \brief How narrow a cell's narrowest triangle is.
  /// \param[in] a_cellIdx The cell, which must be 2D
  /// \return The triangle's width, or more than any if the cell is too flat to have triangles
  //------------------------------------------------------------------------------
  double LeastWidth(int a_cellIdx)
  {
    XMCI_COUNT_CUT_CELL();
    m_anyTriangles = false;
    m_leastWidth = std::numeric_limits<double>::max();
    m_ugrid.GetCellPoints(a_cellIdx, m_cellPoints);
    BuildEarcutTriangles(a_cellIdx, m_cellPoints);
    return m_leastWidth;
  } // LeastWidth
  //------------------------------------------------------------------------------
  /// \brief Whether a cell has any triangles, which one whose points are all in line does not.
  /// \param[in] a_cellIdx The cell, which must be 2D
  /// \return True if it has
  //------------------------------------------------------------------------------
  bool CanBeCut(int a_cellIdx)
  {
    LeastWidth(a_cellIdx);
    return m_anyTriangles;
  } // CanBeCut
  //------------------------------------------------------------------------------
  /// \brief Not called: no cell is cut around its centroid here.
  /// \return No point
  //------------------------------------------------------------------------------
  int AddCentroidPoint(const int /*a_cellIdx*/, const Pt3d& /*a_pt*/) override { return -1; }
  //------------------------------------------------------------------------------
  /// \brief Measures a triangle of the cell being cut.
  /// \param[in] a_pt1 The first corner
  /// \param[in] a_pt2 The second
  /// \param[in] a_pt3 The third
  //------------------------------------------------------------------------------
  void AddTriangle(const int /*a_cellIdx*/,
                   const int a_pt1,
                   const int a_pt2,
                   const int a_pt3) override
  {
    Box box;
    for (const int pt : {a_pt1, a_pt2, a_pt3})
      box.Add(GetPoints()[pt].x, GetPoints()[pt].y);
    m_leastWidth = std::min(m_leastWidth, box.Width());
    m_anyTriangles = true;
  } // AddTriangle
  //------------------------------------------------------------------------------
  /// \brief The points that cells are cut into triangles between.
  /// \return The grid's points
  //------------------------------------------------------------------------------
  const VecPt3d& GetPoints() const override { return m_points; }

private:
  const XmUGrid& m_ugrid;      ///< The grid, for where each cell starts in the cell stream
  const VecPt3d& m_points;     ///< The grid's points
  const VecInt& m_cellstream;  ///< The grid's cells
  double m_leastWidth = 0;     ///< The width of the narrowest triangle so far of the cell being cut
  bool m_anyTriangles = false; ///< Whether the cell being cut has had any triangles so far
  VecDbl m_coordinates;        ///< A cell's points along one axis; kept to reuse its memory
  VecInt m_cellPoints;         ///< A cell's points; kept to reuse its memory
}; // CellTriangles

//------------------------------------------------------------------------------
/// \brief The cells of a grid that an index is of.
/// \param[in] a_ugrid The grid
/// \return All of its 2D cells, ascending
//------------------------------------------------------------------------------
VecInt iCells2d(const XmUGrid& a_ugrid)
{
  VecInt cells;
  const int cellCount = a_ugrid.GetCellCount();
  cells.reserve(cellCount);
  for (int cellIdx = 0; cellIdx < cellCount; ++cellIdx)
  {
    if (a_ugrid.GetCellDimension(cellIdx) == 2)
      cells.push_back(cellIdx);
  }
  return cells;
} // iCells2d
//------------------------------------------------------------------------------
/// \brief Finds the cell with the narrowest of all the triangles that cells are cut into.
///
/// Cutting every cell would cost what the index is here to save, so only those are cut that could
/// have a triangle narrower than any so far, starting with the narrowest cell for a good first
/// one. That is few of them in most grids. It is all of them where every cell has three points in
/// line along an axis, as one beside two smaller cells has, or is the same skewed shape and cut
/// across the way that leaves its triangles wider than they might have been.
/// \param[in] a_triangles What measures the triangles of the grid's cells
/// \param[in] a_narrowestCell The cell whose own box is the narrowest, or -1 if there are none
/// \param[in] a_cells All the grid's 2D cells
/// \return The cell, or -1 if none can be cut
//------------------------------------------------------------------------------
int iCellWithNarrowestTriangle(CellTriangles& a_triangles,
                               int a_narrowestCell,
                               const VecInt& a_cells)
{
  int narrowest = -1;
  // Of a triangle, never just of a cell: one too flat to cut has none, and hides nothing.
  double leastWidth = std::numeric_limits<double>::max();
  auto cut = [&](int a_cellIdx) {
    const double width = a_triangles.LeastWidth(a_cellIdx);
    if (width < leastWidth)
    {
      leastWidth = width;
      narrowest = a_cellIdx;
    }
  };
  if (a_narrowestCell >= 0)
    cut(a_narrowestCell);
  for (const int cellIdx : a_cells)
  {
    if (a_triangles.CouldBeNarrower(cellIdx, leastWidth))
      cut(cellIdx);
  }
  return narrowest;
} // iCellWithNarrowestTriangle

/// The cells whose boxes reach farthest each way, and the one whose box is the narrowest; -1 for
/// each when there are no cells
struct ExtremeBoxes
{
  int m_west = -1;      ///< The cell with the least x
  int m_south = -1;     ///< The cell with the least y
  int m_east = -1;      ///< The cell with the greatest x
  int m_north = -1;     ///< The cell with the greatest y
  int m_narrowest = -1; ///< The cell with the least extent in x or in y
};

//------------------------------------------------------------------------------
/// \brief Finds the cells whose boxes are the extreme ones.
/// \param[in] a_ugrid The grid
/// \param[in] a_cells The cells to look among
/// \return The cells, the first of any that tie
//------------------------------------------------------------------------------
ExtremeBoxes iExtremeBoxes(const XmUGrid& a_ugrid, const VecInt& a_cells)
{
  const VecPt3d& points = a_ugrid.GetLocations();
  const VecInt& cellstream = a_ugrid.GetCellstream();
  ExtremeBoxes extremes;
  Box extents;
  double leastWidth = std::numeric_limits<double>::max();
  for (const int cellIdx : a_cells)
  {
    Box box;
    box.AddCell(points, &cellstream[a_ugrid.GetCellCellstreamIndex(cellIdx)]);
    if (box.m_minX < extents.m_minX)
      extremes.m_west = cellIdx;
    if (box.m_minY < extents.m_minY)
      extremes.m_south = cellIdx;
    if (box.m_maxX > extents.m_maxX)
      extremes.m_east = cellIdx;
    if (box.m_maxY > extents.m_maxY)
      extremes.m_north = cellIdx;
    extents.Add(box.m_minX, box.m_minY);
    extents.Add(box.m_maxX, box.m_maxY);
    if (box.Width() < leastWidth)
    {
      leastWidth = box.Width();
      extremes.m_narrowest = cellIdx;
    }
  }
  return extremes;
} // iExtremeBoxes

//------------------------------------------------------------------------------
/// \brief Finds the cells whose triangles reach farthest each way, and the one with the narrowest.
/// \param[in] a_ugrid The grid
/// \param[in] a_cells All the grid's 2D cells
/// \return Up to five cells, ascending
//------------------------------------------------------------------------------
VecInt iExtremeCells(const XmUGrid& a_ugrid, const VecInt& a_cells)
{
  CellTriangles triangles(a_ugrid);
  auto canBeCut = [&](int a_cellIdx) { return triangles.CanBeCut(a_cellIdx); };
  ExtremeBoxes extremes = iExtremeBoxes(a_ugrid, a_cells);
  const int narrowest = iCellWithNarrowestTriangle(triangles, extremes.m_narrowest, a_cells);
  std::set<int> outermost = {extremes.m_west, extremes.m_south, extremes.m_east, extremes.m_north};
  outermost.erase(-1);
  if (!std::all_of(outermost.begin(), outermost.end(), canBeCut))
  {
    // One is too flat to have any triangles, so it is others whose triangles reach farthest.
    VecInt cells;
    std::copy_if(a_cells.begin(), a_cells.end(), std::back_inserter(cells), canBeCut);
    extremes = iExtremeBoxes(a_ugrid, cells);
    outermost = {extremes.m_west, extremes.m_south, extremes.m_east, extremes.m_north};
  }
  outermost.insert(narrowest);
  outermost.erase(-1);
  return VecInt(outermost.begin(), outermost.end());
} // iExtremeCells

//------------------------------------------------------------------------------
/// \brief Finds the points that are farthest each way.
/// \param[in] a_points The points
/// \return Up to four points, ascending: the first of any that tie, and none for a way that every
///         point's coordinate is not a number
//------------------------------------------------------------------------------
VecInt iExtremePoints(const VecPt3d& a_points)
{
  int west = -1, south = -1, east = -1, north = -1;
  Box extents;
  for (int i = 0; i < static_cast<int>(a_points.size()); ++i)
  {
    const Pt3d& pt = a_points[i];
    if (pt.x < extents.m_minX)
      west = i;
    if (pt.y < extents.m_minY)
      south = i;
    if (pt.x > extents.m_maxX)
      east = i;
    if (pt.y > extents.m_maxY)
      north = i;
    extents.Add(pt.x, pt.y);
  }
  std::set<int> extremes = {west, south, east, north};
  extremes.erase(-1);
  return VecInt(extremes.begin(), extremes.end());
} // iExtremePoints

} // namespace

////////////////////////////////////////////////////////////////////////////////
/// \class XmCellIndex2d::CellBoxes
/// \brief Works out the box around any 2D cell of a grid.
///
/// Worked out each time rather than kept, which for 8 million cells would take 256 MB.
////////////////////////////////////////////////////////////////////////////////
class XmCellIndex2d::CellBoxes
{
public:
  //------------------------------------------------------------------------------
  /// \brief Constructor
  /// \param[in] a_ugrid The grid, which must outlive this
  /// \param[in] a_tolerance How far each side of a cell's box is moved out
  //------------------------------------------------------------------------------
  CellBoxes(const XmUGrid& a_ugrid, double a_tolerance)
  : m_ugrid(a_ugrid)
  , m_points(a_ugrid.GetLocations())
  , m_cellstream(a_ugrid.GetCellstream())
  , m_tolerance(a_tolerance)
  {
  } // CellBoxes
  //------------------------------------------------------------------------------
  /// \brief The box around a cell.
  /// \param[in] a_cellIdx The cell, which must be 2D
  /// \return The box, moved out by the tolerance
  //------------------------------------------------------------------------------
  Box operator()(int a_cellIdx) const
  {
    Box box;
    box.AddCell(m_points, &m_cellstream[m_ugrid.GetCellCellstreamIndex(a_cellIdx)]);
    box.Expand(m_tolerance);
    return box;
  } // operator()

private:
  const XmUGrid& m_ugrid;     ///< The grid, for where each cell starts in the cell stream
  const VecPt3d& m_points;    ///< The grid's points
  const VecInt& m_cellstream; ///< The grid's cells
  double m_tolerance;         ///< How far each side of a box is moved out
}; // XmCellIndex2d::CellBoxes

////////////////////////////////////////////////////////////////////////////////
/// \class XmCellIndex2d::Bins
/// \brief Square bins, all one size, that each list the cells whose boxes touch them.
///
/// One size suits a mesh whose cells are much alike. On a graded one -- a coastal mesh, fine at
/// the shore and coarse in the ocean -- most of the cells can fall in a few of the bins, so a
/// crowded bin has finer bins of its own, sized for what is in it.
////////////////////////////////////////////////////////////////////////////////
class XmCellIndex2d::Bins
{
public:
  Bins(const CellBoxes& a_boxes, const VecInt& a_cells, const Box& a_extents, int a_depth);

  void CellsInBinAt(const Pt3d& a_pt, const int*& a_begin, const int*& a_end) const;
  void AddCellsInBinsAlong(const Pt3d& a_pt0,
                           const Pt3d& a_pt1,
                           double a_pad,
                           VecInt& a_cells) const;

private:
  void ListCells(const CellBoxes& a_boxes, const VecInt& a_cells, const Box& a_extents);
  void SplitCrowdedBins(const CellBoxes& a_boxes, int64_t a_cellCount, int a_depth);

  //------------------------------------------------------------------------------
  /// \brief The column of bins an x falls in; the nearest for one outside them all.
  /// \param[in] a_x The x
  /// \return The column
  //------------------------------------------------------------------------------
  int Column(double a_x) const { return iBinAlongAxis((a_x - m_minX) / m_binSize, m_columns); }
  //------------------------------------------------------------------------------
  /// \brief The row of bins a y falls in; the nearest for one outside them all.
  /// \param[in] a_y The y
  /// \return The row
  //------------------------------------------------------------------------------
  int Row(double a_y) const { return iBinAlongAxis((a_y - m_minY) / m_binSize, m_rows); }
  //------------------------------------------------------------------------------
  /// \brief The bin in a column and row.
  /// \param[in] a_column The column
  /// \param[in] a_row The row
  /// \return The bin
  //------------------------------------------------------------------------------
  int64_t Bin(int a_column, int a_row) const
  {
    return static_cast<int64_t>(a_row) * m_columns + a_column;
  } // Bin

  double m_minX = 0;    ///< West side of the first column
  double m_minY = 0;    ///< South side of the first row
  double m_binSize = 1; ///< Length of a bin's sides
  int m_columns = 1;    ///< Number of columns
  int m_rows = 1;       ///< Number of rows
  /// Where each bin's cells start in m_cells, and after the last bin where they end
  std::vector<int64_t> m_starts;
  VecInt m_cells; ///< The cells of every bin, bin by bin, ascending in each
  /// The finer bins of each crowded bin
  std::unordered_map<int64_t, std::unique_ptr<const Bins>> m_finerBins;
}; // XmCellIndex2d::Bins

//------------------------------------------------------------------------------
/// \brief Sorts cells into bins.
/// \param[in] a_boxes The cells' boxes
/// \param[in] a_cells The cells, ascending
/// \param[in] a_extents Where the bins go. A cell that reaches outside is listed in the bins
///            nearest to where it does, which is also where a search from outside looks.
/// \param[in] a_depth How many bins these are nested in
//------------------------------------------------------------------------------
XmCellIndex2d::Bins::Bins(const CellBoxes& a_boxes,
                          const VecInt& a_cells,
                          const Box& a_extents,
                          int a_depth)
{
  ListCells(a_boxes, a_cells, a_extents);
  if (a_depth < kMaxDepth)
    SplitCrowdedBins(a_boxes, static_cast<int64_t>(a_cells.size()), a_depth);
} // XmCellIndex2d::Bins::Bins
//------------------------------------------------------------------------------
/// \brief Chooses the size of the bins and lists the cells in them.
/// \param[in] a_boxes The cells' boxes
/// \param[in] a_cells The cells, ascending
/// \param[in] a_extents Where the bins go
//------------------------------------------------------------------------------
void XmCellIndex2d::Bins::ListCells(const CellBoxes& a_boxes,
                                    const VecInt& a_cells,
                                    const Box& a_extents)
{
  const int64_t cellCount = static_cast<int64_t>(a_cells.size());
  if (cellCount == 0)
  {
    m_starts.assign(2, 0);
    return;
  }

  m_minX = a_extents.m_minX;
  m_minY = a_extents.m_minY;
  const double width = a_extents.m_maxX - a_extents.m_minX;
  const double height = a_extents.m_maxY - a_extents.m_minY;
  // The second size is for a long thin grid, which would otherwise be cut into far more bins
  // than it has cells.
  m_binSize = std::max(std::sqrt(kCellsPerBin * width * height / cellCount),
                       kCellsPerBin * std::max(width, height) / cellCount);
  // One bin when there is no size to go by: the cells are all at one point, or on a line that a
  // coordinate that is not finite makes endless.
  if (!(m_binSize > 0))
    m_binSize = std::numeric_limits<double>::infinity();

  // Count each bin's cells one place late, so the sums below come out as where each starts.
  for (;;)
  {
    m_columns = iBinAlongAxis(width / m_binSize, std::numeric_limits<int>::max()) + 1;
    m_rows = iBinAlongAxis(height / m_binSize, std::numeric_limits<int>::max()) + 1;
    m_starts.assign(Bin(0, m_rows) + 1, 0);
    int64_t entryCount = 0;
    for (size_t i = 0; i < a_cells.size() && entryCount <= kMaxEntriesPerCell * cellCount; ++i)
    {
      const Box box = a_boxes(a_cells[i]);
      const int column0 = Column(box.m_minX), column1 = Column(box.m_maxX);
      const int row0 = Row(box.m_minY), row1 = Row(box.m_maxY);
      entryCount += static_cast<int64_t>(column1 - column0 + 1) * (row1 - row0 + 1);
      if (entryCount > kMaxEntriesPerCell * cellCount)
        break;
      for (int row = row0; row <= row1; ++row)
      {
        for (int column = column0; column <= column1; ++column)
          ++m_starts[Bin(column, row) + 1];
      }
    }
    if (entryCount <= kMaxEntriesPerCell * cellCount)
      break;
    m_binSize *= 2; // ends at a single bin, if nothing sooner, with one entry for each cell
  }
  for (size_t i = 1; i < m_starts.size(); ++i)
    m_starts[i] += m_starts[i - 1];

  m_cells.resize(m_starts.back());
  std::vector<int64_t> ends(m_starts.begin(), m_starts.end() - 1); // of what is listed so far
  for (const int cellIdx : a_cells)
  {
    const Box box = a_boxes(cellIdx);
    const int column0 = Column(box.m_minX), column1 = Column(box.m_maxX);
    const int row1 = Row(box.m_maxY);
    for (int row = Row(box.m_minY); row <= row1; ++row)
    {
      for (int column = column0; column <= column1; ++column)
        m_cells[ends[Bin(column, row)]++] = cellIdx;
    }
  }
} // XmCellIndex2d::Bins::ListCells
//------------------------------------------------------------------------------
/// \brief Gives every bin that holds too many cells finer bins of its own.
/// \param[in] a_boxes The cells' boxes
/// \param[in] a_cellCount The number of cells in all of the bins
/// \param[in] a_depth How many bins these are nested in
//------------------------------------------------------------------------------
void XmCellIndex2d::Bins::SplitCrowdedBins(const CellBoxes& a_boxes,
                                           int64_t a_cellCount,
                                           int a_depth)
{
  std::vector<int64_t> crowded;
  int64_t entryCount = 0;
  for (int64_t bin = 0; bin + 1 < static_cast<int64_t>(m_starts.size()); ++bin)
  {
    const int64_t binCount = m_starts[bin + 1] - m_starts[bin];
    if (binCount > kCrowdedBin)
    {
      crowded.push_back(bin);
      entryCount += binCount;
    }
  }
  if (entryCount > kMaxCrowdedEntriesPerCell * a_cellCount)
    return;

  for (const int64_t bin : crowded)
  {
    const VecInt cells(m_cells.begin() + m_starts[bin], m_cells.begin() + m_starts[bin + 1]);
    // The finer bins go where the cells are, which can be a small part of this bin, but no
    // farther than its sides: a cell can reach well outside it.
    Box extents;
    for (const int cellIdx : cells)
    {
      const Box box = a_boxes(cellIdx);
      extents.Add(box.m_minX, box.m_minY);
      extents.Add(box.m_maxX, box.m_maxY);
    }
    const double west = m_minX + (bin % m_columns) * m_binSize;
    const double south = m_minY + (bin / m_columns) * m_binSize;
    extents.m_minX = std::max(extents.m_minX, west);
    extents.m_minY = std::max(extents.m_minY, south);
    extents.m_maxX = std::max(extents.m_minX, std::min(extents.m_maxX, west + m_binSize));
    extents.m_maxY = std::max(extents.m_minY, std::min(extents.m_maxY, south + m_binSize));
    m_finerBins.emplace(bin, std::make_unique<const Bins>(a_boxes, cells, extents, a_depth + 1));
  }
} // XmCellIndex2d::Bins::SplitCrowdedBins
//------------------------------------------------------------------------------
/// \brief Finds the bin a point is in.
/// \param[in] a_pt The point
/// \param[out] a_begin The first of the bin's cells, which are in ascending order
/// \param[out] a_end Past the last of them
//------------------------------------------------------------------------------
void XmCellIndex2d::Bins::CellsInBinAt(const Pt3d& a_pt,
                                       const int*& a_begin,
                                       const int*& a_end) const
{
  const int64_t bin = Bin(Column(a_pt.x), Row(a_pt.y));
  if (!m_finerBins.empty())
  {
    const auto finer = m_finerBins.find(bin);
    if (finer != m_finerBins.end())
    {
      finer->second->CellsInBinAt(a_pt, a_begin, a_end);
      return;
    }
  }
  a_begin = m_cells.data() + m_starts[bin];
  a_end = m_cells.data() + m_starts[bin + 1];
} // XmCellIndex2d::Bins::CellsInBinAt
//------------------------------------------------------------------------------
/// \brief Adds the cells of every bin along a segment.
///
/// Goes row by row, and along each only as far as the segment does there, so a segment from
/// corner to corner visits the bins it crosses and not all of them.
/// \param[in] a_pt0 The segment's start
/// \param[in] a_pt1 The segment's end
/// \param[in] a_pad How near the segment a bin counts as on it
/// \param[in,out] a_cells The cells, added to in no order; one in several bins is repeated
//------------------------------------------------------------------------------
void XmCellIndex2d::Bins::AddCellsInBinsAlong(const Pt3d& a_pt0,
                                              const Pt3d& a_pt1,
                                              double a_pad,
                                              VecInt& a_cells) const
{
  const double unbounded = std::numeric_limits<double>::infinity();
  const int lastRow = Row(std::max(a_pt0.y, a_pt1.y) + a_pad);
  for (int row = Row(std::min(a_pt0.y, a_pt1.y) - a_pad); row <= lastRow; ++row)
  {
    // The first and last rows also list what lies beyond them.
    const double south = row == 0 ? -unbounded : m_minY + row * m_binSize - a_pad;
    const double north = row == m_rows - 1 ? unbounded : m_minY + (row + 1) * m_binSize + a_pad;
    double from = 0, to = 1;
    if (!iClipToSides(a_pt0.y, a_pt1.y - a_pt0.y, south, north, from, to))
      continue;
    // The ends as they are, not worked out: none of the way to an infinite one is not a number.
    const double x0 = from > 0 ? a_pt0.x + from * (a_pt1.x - a_pt0.x) : a_pt0.x;
    const double x1 = to < 1 ? a_pt0.x + to * (a_pt1.x - a_pt0.x) : a_pt1.x;
    const int lastColumn = Column(std::max(x0, x1) + a_pad);
    for (int column = Column(std::min(x0, x1) - a_pad); column <= lastColumn; ++column)
    {
      const int64_t bin = Bin(column, row);
      const auto finer = m_finerBins.find(bin);
      if (finer != m_finerBins.end())
        finer->second->AddCellsInBinsAlong(a_pt0, a_pt1, a_pad, a_cells);
      else
        a_cells.insert(a_cells.end(), m_cells.begin() + m_starts[bin],
                       m_cells.begin() + m_starts[bin + 1]);
    }
  }
} // XmCellIndex2d::Bins::AddCellsInBinsAlong

////////////////////////////////////////////////////////////////////////////////
/// \class XmCellIndex2d
/// \brief Finds the 2D cells of an XmUGrid near a point or along a segment.
///
/// It goes by the cells' boxes, so what it finds is every cell that could hold the point or
/// touch the segment, and a few that only come close. Cells of any other dimension are left
/// out, as they are from a grid's triangles.
///
/// The index is of where the grid's points are when it is made. If they move after that, it is
/// wrong.
///
/// Not thread safe: it keeps the extreme cells that it finds when they are first asked for.
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
/// \brief Indexes a grid's 2D cells.
/// \param[in] a_ugrid The grid
//------------------------------------------------------------------------------
XmCellIndex2d::XmCellIndex2d(std::shared_ptr<const XmUGrid> a_ugrid)
: m_ugrid(std::move(a_ugrid))
{
  const VecPt3d& points = m_ugrid->GetLocations();
  m_extremePoints = iExtremePoints(points);
  Box extents;
  for (const int pointIdx : m_extremePoints)
    extents.Add(points[pointIdx].x, points[pointIdx].y);
  const double diagonal =
    std::hypot(extents.m_maxX - extents.m_minX, extents.m_maxY - extents.m_minY);
  m_boxTolerance = diagonal / kBoxToleranceDivisor;
  m_boxes = std::make_unique<const CellBoxes>(*m_ugrid, m_boxTolerance);
  m_segmentPad = diagonal * kSegmentPadFactor;

  m_bins = std::make_unique<const Bins>(*m_boxes, iCells2d(*m_ugrid), extents, 0);
} // XmCellIndex2d::XmCellIndex2d
//------------------------------------------------------------------------------
/// \brief Destructor. Here, where the classes it deletes are defined.
//------------------------------------------------------------------------------
XmCellIndex2d::~XmCellIndex2d() = default;
//------------------------------------------------------------------------------
/// \brief Finds the cells that may hold a point.
/// \param[in] a_pt The point
/// \param[out] a_cells Every cell whose box the point is in, ascending
//------------------------------------------------------------------------------
void XmCellIndex2d::CellsAtPoint(const Pt3d& a_pt, VecInt& a_cells) const
{
  a_cells.clear();
  const int* cell = nullptr;
  const int* end = nullptr;
  m_bins->CellsInBinAt(a_pt, cell, end);
  XMCI_COUNT_CELLS(end - cell);
  for (; cell != end; ++cell)
  {
    if ((*m_boxes)(*cell).Contains(a_pt))
      a_cells.push_back(*cell);
  }
} // XmCellIndex2d::CellsAtPoint
//------------------------------------------------------------------------------
/// \brief Finds the cells that a segment may touch.
/// \param[in] a_pt0 The segment's start
/// \param[in] a_pt1 The segment's end
/// \param[out] a_cells Every cell whose box the segment touches or all but touches, ascending
//------------------------------------------------------------------------------
void XmCellIndex2d::CellsAlongSegment(const Pt3d& a_pt0, const Pt3d& a_pt1, VecInt& a_cells) const
{
  a_cells.clear();
  m_bins->AddCellsInBinsAlong(a_pt0, a_pt1, m_segmentPad, a_cells);
  XMCI_COUNT_CELLS(static_cast<int64_t>(a_cells.size()));
  std::sort(a_cells.begin(), a_cells.end());
  a_cells.erase(std::unique(a_cells.begin(), a_cells.end()), a_cells.end());
  a_cells.erase(std::remove_if(a_cells.begin(), a_cells.end(),
                               [&](int a_cellIdx) {
                                 Box box = (*m_boxes)(a_cellIdx);
                                 box.Expand(m_segmentPad);
                                 return !iSegmentTouchesBox(a_pt0, a_pt1, box);
                               }),
                a_cells.end());
} // XmCellIndex2d::CellsAlongSegment
//------------------------------------------------------------------------------
/// \brief The cells whose triangles reach farthest west, south, east and north, and the one with
///        the triangle that is narrowest, in x or in y.
///
/// Whatever sizes its tolerances by the extents of the cells it is given, or by the narrowest of
/// the triangles they are cut into between their own points, sizes them by the whole grid's when
/// these are among them. A cell too flat to be cut has no triangles, so it is never one of these.
///
/// They are found the first time they are asked for. In a grid where that takes cutting every cell
/// -- see iCellWithNarrowestTriangle -- it takes many times as long as the rest of the index.
/// \return Up to five cells, ascending
//------------------------------------------------------------------------------
const VecInt& XmCellIndex2d::ExtremeCells() const
{
  if (!m_extremeCells)
    m_extremeCells = iExtremeCells(*m_ugrid, iCells2d(*m_ugrid));
  return *m_extremeCells;
} // XmCellIndex2d::ExtremeCells
//------------------------------------------------------------------------------
/// \brief The grid's points that are farthest west, south, east and north, whether or not a cell
///        uses them.
///
/// Whatever sizes a tolerance by the extents of all the points it is given, used or not, sizes it
/// by the whole grid's when these are among them.
/// \return Up to four points, ascending
//------------------------------------------------------------------------------
const VecInt& XmCellIndex2d::ExtremePoints() const
{
  return m_extremePoints;
} // XmCellIndex2d::ExtremePoints
//------------------------------------------------------------------------------
/// \brief How far outside the box around its points a cell can be found from.
///
/// The box around any part of a cell, moved out by this, is inside the one the cell is found by.
/// \return The distance: a billionth of the grid's diagonal
//------------------------------------------------------------------------------
double XmCellIndex2d::BoxTolerance() const
{
  return m_boxTolerance;
} // XmCellIndex2d::BoxTolerance

} // namespace xms

#ifdef CXX_TEST
////////////////////////////////////////////////////////////////////////////////
// UNIT TESTS
////////////////////////////////////////////////////////////////////////////////

#include <xmsgridtrace/gridtrace/detail/XmCellIndex2d.t.h>

#include <iomanip>
#include <random>
#include <sstream>
#include <string>
#include <utility>

#include <xmscore/misc/XmLog.h>
#include <xmscore/misc/xmstype.h> // XM_PI
#include <xmscore/testing/TestTools.h>
#include <xmsextractor/ugrid/XmUGridTriangles2d.h>

//----- Namespace declaration --------------------------------------------------

using namespace xms;

namespace
{
/// \brief A grid and what to call it when a test fails on it.
typedef std::pair<std::string, std::shared_ptr<XmUGrid>> NamedGrid;

//------------------------------------------------------------------------------
/// \brief Builds a grid of quads from where its columns and rows of points are.
/// \param[in] a_x The x of each column of points
/// \param[in] a_y The y of each row of points
/// \param[in] a_shift How far to move each interior point at most, to distort the cells
/// \return The grid
//------------------------------------------------------------------------------
std::shared_ptr<XmUGrid> iQuads(const VecDbl& a_x, const VecDbl& a_y, double a_shift = 0)
{
  std::mt19937 random(5);
  std::uniform_real_distribution<double> shift(-a_shift, a_shift);
  const int columns = (int)a_x.size(), rows = (int)a_y.size();
  VecPt3d points;
  VecInt cells;
  for (int row = 0; row < rows; ++row)
  {
    for (int column = 0; column < columns; ++column)
    {
      const double dx = shift(random), dy = shift(random);
      points.push_back({a_x[column] + dx, a_y[row] + dy, 0});
      if (column > 0 && row > 0)
      {
        const int pt = row * columns + column;
        cells.insert(cells.end(), {XMU_QUAD, 4, pt - columns - 1, pt - columns, pt, pt - 1});
      }
    }
  }
  return XmUGrid::New(points, cells);
} // iQuads
//------------------------------------------------------------------------------
/// \brief Evenly spaced coordinates.
/// \param[in] a_start The first
/// \param[in] a_spacing The distance between each and the next
/// \param[in] a_count How many
/// \return The coordinates
//------------------------------------------------------------------------------
VecDbl iEven(double a_start, double a_spacing, int a_count)
{
  VecDbl coordinates;
  for (int i = 0; i < a_count; ++i)
    coordinates.push_back(a_start + i * a_spacing);
  return coordinates;
} // iEven
//------------------------------------------------------------------------------
/// \brief Coordinates whose spacing grows by the same ratio from each to the next.
/// \param[in] a_first The first spacing
/// \param[in] a_last The last spacing
/// \param[in] a_count How many coordinates
/// \return The coordinates, from zero
//------------------------------------------------------------------------------
VecDbl iGraded(double a_first, double a_last, int a_count)
{
  const double ratio = std::pow(a_last / a_first, 1.0 / (a_count - 2));
  VecDbl coordinates = {0};
  for (double spacing = a_first; (int)coordinates.size() < a_count; spacing *= ratio)
    coordinates.push_back(coordinates.back() + spacing);
  return coordinates;
} // iGraded
//------------------------------------------------------------------------------
/// \brief Grids that each take bins a different way.
/// \return The grids
//------------------------------------------------------------------------------
std::vector<NamedGrid> iGrids()
{
  std::vector<NamedGrid> grids;
  grids.emplace_back("one cell", iQuads({0, 1}, {0, 1}));
  grids.emplace_back("distorted, projected coordinates",
                     iQuads(iEven(500000, 1, 40), iEven(4000000, 1, 30), .3));
  grids.emplace_back("graded", iQuads(iGraded(1, 10000, 70), iGraded(1, 10000, 70)));
  grids.emplace_back("one long row", iQuads(iEven(0, 10, 400), {0, 1e-3}));

  // Cells with a cluster of small ones a long way off, which one size of bin cannot suit.
  std::shared_ptr<XmUGrid> cluster = iQuads(iEven(0, .001, 30), iEven(0, .001, 30));
  VecPt3d points = cluster->GetLocations();
  VecInt cells = cluster->GetCellstream();
  const int first = (int)points.size();
  points.insert(points.end(), {{1e6, 1e6, 0}, {1e6 + 9, 1e6, 0}, {1e6, 1e6 + 9, 0}});
  cells.insert(cells.end(), {XMU_TRIANGLE, 3, first, first + 1, first + 2});
  grids.emplace_back("a far off cell", XmUGrid::New(points, cells));

  // Slivers from one point, which crowd its bin however finely it is cut.
  points = {{0, 0, 0}};
  cells.clear();
  const int slivers = 300;
  for (int i = 0; i <= slivers; ++i)
  {
    const double angle = 2 * XM_PI * i / slivers;
    points.push_back({100 * cos(angle), 100 * sin(angle), 0});
    if (i > 0)
      cells.insert(cells.end(), {XMU_TRIANGLE, 3, 0, i, i + 1});
  }
  grids.emplace_back("slivers around a point", XmUGrid::New(points, cells));
  return grids;
} // iGrids
//------------------------------------------------------------------------------
/// \brief Picks points in, on and around a grid.
/// \param[in] a_ugrid The grid
/// \param[in] a_count How many
/// \return The points
//------------------------------------------------------------------------------
VecPt3d iPointsAround(const XmUGrid& a_ugrid, int a_count)
{
  std::mt19937 random(11);
  std::uniform_real_distribution<double> unit(0, 1);
  Pt3d low, high;
  a_ugrid.GetExtents(low, high);
  const VecPt3d& corners = a_ugrid.GetLocations();
  VecPt3d points;
  while ((int)points.size() < a_count)
  {
    // Anywhere over the grid and a little past it, which a graded grid's small cells are too
    // little of to be found by; at a corner; and between two that are next to each other.
    points.push_back({low.x + (1.2 * unit(random) - .1) * (high.x - low.x),
                      low.y + (1.2 * unit(random) - .1) * (high.y - low.y), 0});
    const size_t corner = (size_t)(unit(random) * (corners.size() - 1));
    points.push_back(corners[corner]);
    const double along = unit(random);
    points.push_back(corners[corner] * (1 - along) + corners[corner + 1] * along);
  }
  return points;
} // iPointsAround
//------------------------------------------------------------------------------
/// \brief The box around a cell, the slow and simple way.
/// \param[in] a_ugrid The grid
/// \param[in] a_cellIdx The cell
/// \return The box
//------------------------------------------------------------------------------
Box iBoxOf(const XmUGrid& a_ugrid, int a_cellIdx)
{
  Box box;
  for (int pt : a_ugrid.GetCellPoints(a_cellIdx))
    box.Add(a_ugrid.GetLocations()[pt].x, a_ugrid.GetLocations()[pt].y);
  return box;
} // iBoxOf
//------------------------------------------------------------------------------
/// \brief The length of a grid's diagonal, which the index's tolerances are fractions of.
/// \param[in] a_ugrid The grid
/// \return The length
//------------------------------------------------------------------------------
double iDiagonal(const XmUGrid& a_ugrid)
{
  Pt3d low, high;
  a_ugrid.GetExtents(low, high);
  return std::hypot(high.x - low.x, high.y - low.y);
} // iDiagonal
//------------------------------------------------------------------------------
/// \brief Three unit squares and, between them, a much wider cell that is cut into a sliver.
///
/// The wide cell is a dart, and its inner corner leaves only one way to cut it: into a triangle
/// as wide as it is, and one .01 wide along its right side.
/// \return The grid: cells 0 and 2 the squares it reaches farthest with, 1 the dart, and 3 a
///         square like the others
//------------------------------------------------------------------------------
std::shared_ptr<XmUGrid> iSquaresAndADart()
{
  const VecPt3d points = {{0, 0, 0},     {1, 0, 0},   {1, 1, 0},   {0, 1, 0},      // south west
                          {15.01, 5, 0}, {15, 15, 0}, {10, 5, 0},  {15.002, 8, 0}, // the dart
                          {20, 20, 0},   {21, 20, 0}, {21, 21, 0}, {20, 21, 0},    // north east
                          {5, 5, 0},     {6, 5, 0},   {6, 6, 0},   {5, 6, 0}};
  VecInt cellstream;
  for (int i = 0; i < 16; i += 4)
    cellstream.insert(cellstream.end(), {XMU_QUAD, 4, i, i + 1, i + 2, i + 3});
  return XmUGrid::New(points, cellstream);
} // iSquaresAndADart
//------------------------------------------------------------------------------
/// \brief The width of the narrowest triangle that some cells of a grid are cut into.
/// \param[in] a_ugrid The grid
/// \param[in] a_cells The cells, or none for all of them
/// \return The lesser of the triangle's extents in x and in y
//------------------------------------------------------------------------------
double iNarrowestTriangleOf(const XmUGrid& a_ugrid, const VecInt& a_cells)
{
  double least = std::numeric_limits<double>::max();
  for (int cellIdx = 0; cellIdx < a_ugrid.GetCellCount(); ++cellIdx)
  {
    if (!a_cells.empty() && std::find(a_cells.begin(), a_cells.end(), cellIdx) == a_cells.end())
      continue;
    // Cut the way a data extractor cuts them, from a grid of just this cell.
    VecPt3d corners;
    a_ugrid.GetCellLocations(cellIdx, corners);
    VecInt cellstream = {XMU_POLYGON, (int)corners.size()};
    for (int i = 0; i < (int)corners.size(); ++i)
      cellstream.push_back(i);
    BSHP<XmUGridTriangles2d> cut = XmUGridTriangles2d::New();
    cut->BuildTriangles(*XmUGrid::New(corners, cellstream), XmUGridTriangles2d::PO_NO_POINTS);
    const VecInt& triangles = cut->GetTriangles();
    for (size_t i = 0; i < triangles.size(); i += 3)
    {
      Box box;
      for (size_t j = i; j < i + 3; ++j)
        box.Add(cut->GetPoints()[triangles[j]].x, cut->GetPoints()[triangles[j]].y);
      least = std::min({least, box.m_maxX - box.m_minX, box.m_maxY - box.m_minY});
    }
  }
  return least;
} // iNarrowestTriangleOf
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
} // namespace

////////////////////////////////////////////////////////////////////////////////
/// \class XmCellIndex2dUnitTests
/// \brief Tests functionality of XmCellIndex2d
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
/// \brief A point's cells are those a look at every cell's box finds, in the same order.
//------------------------------------------------------------------------------
void XmCellIndex2dUnitTests::testCellsAtPointMatchesEveryCellsBox()
{
  for (const NamedGrid& grid : iGrids())
  {
    TSM_ASSERT(grid.first, grid.second);
    std::vector<Box> boxes;
    for (int cellIdx = 0; cellIdx < grid.second->GetCellCount(); ++cellIdx)
    {
      boxes.push_back(iBoxOf(*grid.second, cellIdx));
      boxes.back().Expand(iDiagonal(*grid.second) / 1e9);
    }

    const XmCellIndex2d index(grid.second);
    VecInt cells;
    int found = 0;
    for (const Pt3d& pt : iPointsAround(*grid.second, 900))
    {
      VecInt expected;
      for (int cellIdx = 0; cellIdx < (int)boxes.size(); ++cellIdx)
      {
        if (boxes[cellIdx].Contains(pt))
          expected.push_back(cellIdx);
      }
      index.CellsAtPoint(pt, cells);
      TSM_ASSERT_EQUALS(grid.first + iName(pt), expected, cells);
      found += (int)cells.size();
    }
    TSM_ASSERT(grid.first, found > 600); // or the points were all off the grid
  }
} // XmCellIndex2dUnitTests::testCellsAtPointMatchesEveryCellsBox
//------------------------------------------------------------------------------
/// \brief A segment's cells are those a look at every cell's box finds, in the same order.
///
/// The segments run between the points of the test above, so they are of every length, and
/// start and end on corners, edges and outside of the grid.
//------------------------------------------------------------------------------
void XmCellIndex2dUnitTests::testCellsAlongSegmentMatchesEveryCellsBox()
{
  for (const NamedGrid& grid : iGrids())
  {
    std::vector<Box> boxes;
    for (int cellIdx = 0; cellIdx < grid.second->GetCellCount(); ++cellIdx)
    {
      boxes.push_back(iBoxOf(*grid.second, cellIdx));
      boxes.back().Expand(iDiagonal(*grid.second) * (1e-5 + 1e-9));
    }

    const XmCellIndex2d index(grid.second);
    const VecPt3d points = iPointsAround(*grid.second, 600);
    VecInt cells;
    int found = 0;
    for (size_t i = 0; i + 1 < points.size(); ++i)
    {
      VecInt expected;
      for (int cellIdx = 0; cellIdx < (int)boxes.size(); ++cellIdx)
      {
        if (iSegmentTouchesBox(points[i], points[i + 1], boxes[cellIdx]))
          expected.push_back(cellIdx);
      }
      index.CellsAlongSegment(points[i], points[i + 1], cells);
      TSM_ASSERT_EQUALS(grid.first + iName(points[i]) + iName(points[i + 1]), expected, cells);
      found += (int)cells.size();
    }
    TSM_ASSERT(grid.first, found > 400);
  }
} // XmCellIndex2dUnitTests::testCellsAlongSegmentMatchesEveryCellsBox
//------------------------------------------------------------------------------
/// \brief Segments whose cells are plain to see, for a check that shares no code with the index.
///
/// Four by four unit squares, numbered from the south west along each row.
//------------------------------------------------------------------------------
void XmCellIndex2dUnitTests::testCellsAlongSegmentsWorkedByHand()
{
  const XmCellIndex2d index(iQuads(iEven(0, 1, 5), iEven(0, 1, 5)));
  const std::vector<std::pair<VecPt3d, VecInt>> cases = {
    {{{.5, .5, 0}, {2.5, .5, 0}}, {0, 1, 2}},       // east along a row
    {{{2.5, .5, 0}, {.5, .5, 0}}, {0, 1, 2}},       // and back
    {{{1.5, 3.5, 0}, {1.5, 1.5, 0}}, {5, 9, 13}},   // south down a column
    {{{.5, .25, 0}, {1.5, 1.75, 0}}, {0, 1, 4, 5}}, // through the point (1, 1)
    {{{.5, .75, 0}, {1.25, 1.5, 0}}, {0, 4, 5}},    // past it on the upper side
    {{{1.5, 1.5, 0}, {1.5, 1.5, 0}}, {5}},          // no length
    {{{1, .5, 0}, {1, .6, 0}}, {0, 1}},             // along an edge
    {{{3.5, 3.5, 0}, {9, 3.5, 0}}, {15}},           // off the grid
    {{{-1, 2.5, 0}, {9, 2.5, 0}}, {8, 9, 10, 11}},  // right across it
    {{{-1, 3.5, 0}, {.5, 5, 0}}, {}},               // around its corner
    {{{5, 0, 0}, {5, 4, 0}}, {}},                   // beside it
  };
  VecInt cells;
  for (size_t i = 0; i < cases.size(); ++i)
  {
    index.CellsAlongSegment(cases[i].first[0], cases[i].first[1], cells);
    TSM_ASSERT_EQUALS(std::to_string(i), cases[i].second, cells);
  }
} // XmCellIndex2dUnitTests::testCellsAlongSegmentsWorkedByHand
//------------------------------------------------------------------------------
/// \brief A step that an endless vector takes to infinity still finds the cell it starts in.
//------------------------------------------------------------------------------
void XmCellIndex2dUnitTests::testSegmentWithAnEndAtInfinity()
{
  const double far = std::numeric_limits<double>::infinity();
  const int side = 40;
  const XmCellIndex2d index(iQuads(iEven(0, 1, side + 1), iEven(0, 1, side + 1)));
  const Pt3d start(30.5, 20.5, 0);
  VecInt cells;
  for (const Pt3d& end : {Pt3d(far, 20.5, 0), Pt3d(-far, 20.5, 0), Pt3d(far, 25, 0),
                          Pt3d(30.5, far, 0), Pt3d(31, -far, 0), Pt3d(far, far, 0)})
  {
    index.CellsAlongSegment(start, end, cells);
    TSM_ASSERT("to" + iName(end), std::binary_search(cells.begin(), cells.end(), 20 * side + 30));
  }
} // XmCellIndex2dUnitTests::testSegmentWithAnEndAtInfinity
//------------------------------------------------------------------------------
/// \brief A point on an edge, or a hair off it, is in the cells on both sides of it.
//------------------------------------------------------------------------------
void XmCellIndex2dUnitTests::testPointOnASharedEdgeFindsBothCells()
{
  const XmCellIndex2d index(iQuads({0, 1, 2}, {0, 1}));
  VecInt cells;
  index.CellsAtPoint({1, .5, 0}, cells);
  TS_ASSERT_EQUALS(VecInt({0, 1}), cells);
  index.CellsAtPoint({1 + 1e-9, .5, 0}, cells); // the tolerance is sqrt(5) / 1e9
  TS_ASSERT_EQUALS(VecInt({0, 1}), cells);
  index.CellsAtPoint({1 + 1e-6, .5, 0}, cells);
  TS_ASSERT_EQUALS(VecInt({1}), cells);
} // XmCellIndex2dUnitTests::testPointOnASharedEdgeFindsBothCells
//------------------------------------------------------------------------------
/// \brief Lines and solids are left out, as they are from a grid's triangles.
//------------------------------------------------------------------------------
void XmCellIndex2dUnitTests::testOnlyTwoDimensionalCellsAreFound()
{
  const VecPt3d points = {{0, 0, 0}, {1, 0, 0}, {1, 1, 0}, {0, 1, 0}, {0, 0, 1}};
  const VecInt cells = {XMU_LINE, 2, 0, 2, XMU_TETRA, 4, 0, 1, 2, 4, XMU_QUAD, 4, 0, 1, 2, 3};
  const XmCellIndex2d index(XmUGrid::New(points, cells));
  VecInt found;
  index.CellsAtPoint({.5, .5, 0}, found);
  TS_ASSERT_EQUALS(VecInt({2}), found);
  index.CellsAlongSegment({-1, .5, 0}, {2, .5, 0}, found);
  TS_ASSERT_EQUALS(VecInt({2}), found);
} // XmCellIndex2dUnitTests::testOnlyTwoDimensionalCellsAreFound
//------------------------------------------------------------------------------
/// \brief A grid with no 2D cells, or nothing in it at all, has no cells to find.
//------------------------------------------------------------------------------
void XmCellIndex2dUnitTests::testGridWithNoCellsFindsNone()
{
  const VecPt3d points = {{0, 0, 0}, {1, 0, 0}};
  const std::vector<NamedGrid> grids = {{"nothing", XmUGrid::New()},
                                        {"only points", XmUGrid::New(points, VecInt())},
                                        {"only a line", XmUGrid::New(points, {XMU_LINE, 2, 0, 1})}};
  for (const NamedGrid& grid : grids)
  {
    const XmCellIndex2d index(grid.second);
    VecInt cells = {7}; // what an earlier search left behind
    index.CellsAtPoint({.5, 0, 0}, cells);
    TSM_ASSERT_EQUALS(grid.first, VecInt(), cells);
    cells = {7};
    index.CellsAlongSegment({0, 0, 0}, {1, 0, 0}, cells);
    TSM_ASSERT_EQUALS(grid.first, VecInt(), cells);
    TSM_ASSERT_EQUALS(grid.first, VecInt(), index.ExtremeCells());
  }
} // XmCellIndex2dUnitTests::testGridWithNoCellsFindsNone
//------------------------------------------------------------------------------
/// \brief A point that is not a number is in no cell. A field that is not one leads to it.
//------------------------------------------------------------------------------
void XmCellIndex2dUnitTests::testNotANumberIsNotFound()
{
  const double nan = std::numeric_limits<double>::quiet_NaN();
  const XmCellIndex2d index(iQuads(iEven(0, 1, 20), iEven(0, 1, 20)));
  VecInt cells;
  index.CellsAtPoint({nan, nan, 0}, cells);
  TS_ASSERT_EQUALS(VecInt(), cells);
  index.CellsAtPoint({5, nan, 0}, cells);
  TS_ASSERT_EQUALS(VecInt(), cells);

  // Nor does a point of the grid that is not one keep the cells without it from being found.
  const XmCellIndex2d spoiled(
    XmUGrid::New({{0, 0, 0}, {1, 0, 0}, {1.1, 1, 0}, {0, 1, 0}, {2, nan, 0}, {nan, 1, 0}},
                 {XMU_QUAD, 4, 0, 1, 2, 3, XMU_QUAD, 4, 1, 4, 5, 2}));
  spoiled.CellsAtPoint({.5, .5, 0}, cells);
  TS_ASSERT_EQUALS(VecInt({0}), cells);
  const VecInt& extremes = spoiled.ExtremeCells();
  TS_ASSERT(std::find(extremes.begin(), extremes.end(), 0) != extremes.end());
} // XmCellIndex2dUnitTests::testNotANumberIsNotFound
//------------------------------------------------------------------------------
/// \brief A search of a graded mesh looks at a few cells, wherever in the mesh it is.
///
/// Bins of one size sized for 4 cells hold thousands of this mesh's small ones.
//------------------------------------------------------------------------------
void XmCellIndex2dUnitTests::testGradedMeshLooksAtFewCells()
{
  const VecDbl coordinates = iGraded(1, 10000, 301);
  const XmCellIndex2d index(iQuads(coordinates, coordinates));
  VecInt cells;
  int64_t most = 0;
  for (size_t i = 0; i + 1 < coordinates.size(); ++i)
  {
    const double middle = (coordinates[i] + coordinates[i + 1]) / 2;
    g_cellsLookedAt = 0;
    index.CellsAtPoint({middle, middle, 0}, cells);
    TSM_ASSERT_EQUALS("cell " + std::to_string(i), size_t(1), cells.size());
    most = std::max(most, g_cellsLookedAt);
  }
  TS_ASSERT(most > 0);
  TS_ASSERT_LESS_THAN_EQUALS(most, kCrowdedBin);
} // XmCellIndex2dUnitTests::testGradedMeshLooksAtFewCells
//------------------------------------------------------------------------------
/// \brief A segment from corner to corner looks at the cells along it and not at all of them.
//------------------------------------------------------------------------------
void XmCellIndex2dUnitTests::testLongSegmentLooksOnlyAlongItself()
{
  const int side = 200;
  const XmCellIndex2d index(iQuads(iEven(0, 1, side + 1), iEven(0, 1, side + 1)));
  VecInt cells;
  g_cellsLookedAt = 0;
  index.CellsAlongSegment({0, 0, 0}, {200, 200, 0}, cells);
  // The cells on the diagonal, and the two that touch it at each corner between them.
  TS_ASSERT_EQUALS(size_t(side + 2 * (side - 1)), cells.size());
  // A bin is two cells wide and also lists the cells that touch its sides, so up to 16. The
  // segment goes through three for every two rows of cells: 24 a row, of the 200 there are.
  TS_ASSERT_LESS_THAN(g_cellsLookedAt, 25 * side);
} // XmCellIndex2dUnitTests::testLongSegmentLooksOnlyAlongItself
//------------------------------------------------------------------------------
/// \brief The extreme cells are those that reach farthest and the narrowest, each listed once.
//------------------------------------------------------------------------------
void XmCellIndex2dUnitTests::testExtremeCells()
{
  // Five triangles in a row. The second is the farthest both north and south, the third nothing
  // much, and the fourth the narrowest. The line and the last point, past them all, are not a
  // 2D cell's.
  const VecPt3d points = {
    {0, 0, 0},   {1, 0, 0},  {0, 1, 0},    // west
    {2, -5, 0},  {3, -5, 0}, {2, 5, 0},    // south and north
    {4, 0, 0},   {5, 0, 0},  {4, 1, 0},    //
    {6, 0, 0},   {7, 0, 0},  {6.5, .2, 0}, // narrowest
    {8, 0, 0},   {9, 0, 0},  {8, 1, 0},    // east
    {-50, 0, 0}, {50, 0, 0}, {0, 90, 0},   // no 2D cell's
  };
  VecInt cellstream = {XMU_LINE, 2, 15, 16};
  for (int i = 0; i < 15; i += 3)
    cellstream.insert(cellstream.end(), {XMU_TRIANGLE, 3, i, i + 1, i + 2});
  const XmCellIndex2d index(XmUGrid::New(points, cellstream));
  const VecInt expected = {1, 2, 4, 5};
  TS_ASSERT_EQUALS(expected, index.ExtremeCells());

  const XmCellIndex2d noCells(XmUGrid::New(points, {}));
  TS_ASSERT(noCells.ExtremeCells().empty());
} // XmCellIndex2dUnitTests::testExtremeCells
//------------------------------------------------------------------------------
/// \brief The extreme points are the farthest each way, whether or not a cell uses them.
//------------------------------------------------------------------------------
void XmCellIndex2dUnitTests::testExtremePoints()
{
  const double nan = std::numeric_limits<double>::quiet_NaN();
  // The triangle's own points are extreme in no way but south, where the first of two that tie is
  // the one. A coordinate that is not a number leaves the point's other one to count.
  const VecPt3d points = {{nan, nan, 0}, {0, 0, 0},  {1, 0, 0},   {0, 1, 0},
                          {-9, 5, 0},    {9, .5, 0}, {nan, 7, 0}, {3, 2, 0}};
  const XmCellIndex2d index(XmUGrid::New(points, {XMU_TRIANGLE, 3, 1, 2, 3}));
  TS_ASSERT_EQUALS(VecInt({1, 4, 5, 6}), index.ExtremePoints());

  const XmCellIndex2d onePoint(XmUGrid::New({{2, 3, 0}}, {}));
  TS_ASSERT_EQUALS(VecInt({0}), onePoint.ExtremePoints());
  const XmCellIndex2d noPoints(XmUGrid::New());
  TS_ASSERT(noPoints.ExtremePoints().empty());
} // XmCellIndex2dUnitTests::testExtremePoints
//------------------------------------------------------------------------------
/// \brief The narrowest triangle of the whole grid is among those of the extreme cells.
///
/// GmMultiPolyIntersector sizes a tolerance by it, so without it a step can be cut elsewhere. It
/// need not be in the narrowest cell: here is a dart ten times as wide as the squares beside it.
//------------------------------------------------------------------------------
void XmCellIndex2dUnitTests::testExtremeCellsHoldTheNarrowestTriangle()
{
  const XmCellIndex2d dart(iSquaresAndADart());
  const VecInt expected = {0, 1, 2};
  TS_ASSERT_EQUALS(expected, dart.ExtremeCells());
} // XmCellIndex2dUnitTests::testExtremeCellsHoldTheNarrowestTriangle
//------------------------------------------------------------------------------
/// \brief Cells whose points are all in line are cut into no triangles, so they are not extreme
///        ones, however narrow they are or however far they reach.
//------------------------------------------------------------------------------
void XmCellIndex2dUnitTests::testFlatCellsAreNotExtremeCells()
{
  const VecPt3d points = iSquaresAndADart()->GetLocations();
  const VecInt cellstream = iSquaresAndADart()->GetCellstream();
  const XmCellIndex2d withoutFlat(iSquaresAndADart());
  const int pointCount = static_cast<int>(points.size());
  for (const double x : {5.0, 500.0})
  {
    const std::string where = "flat cell at x = " + std::to_string(x);
    VecPt3d withFlat = points;
    withFlat.insert(withFlat.end(), {{x, 8, 0}, {x, 9, 0}, {x, 10, 0}, {x, 11, 0}});
    VecInt cells = cellstream;
    cells.insert(cells.end(),
                 {XMU_QUAD, 4, pointCount, pointCount + 1, pointCount + 2, pointCount + 3});
    XmLog::Instance().GetAndClearStack();
    const XmCellIndex2d index(XmUGrid::New(withFlat, cells));
    TSM_ASSERT_EQUALS(where, withoutFlat.ExtremeCells(), index.ExtremeCells());
    // The grid's triangles are made with the same complaint about a cell that has none.
    const MessageStack messages = XmLog::Instance().GetAndClearStack();
    TSM_ASSERT(where, !messages.empty());
    for (const auto& message : messages)
      TSM_ASSERT_EQUALS(where, "Unable to split cell number 5 into triangles.", message.second);
  }
} // XmCellIndex2dUnitTests::testFlatCellsAreNotExtremeCells
//------------------------------------------------------------------------------
/// \brief The narrowest triangle of the extreme cells is the narrowest there is, whatever the
///        grid.
//------------------------------------------------------------------------------
void XmCellIndex2dUnitTests::testExtremeCellsHoldTheNarrowestTriangleOfAnyGrid()
{
  std::vector<NamedGrid> grids = iGrids();
  grids.emplace_back("a dart", iSquaresAndADart());
  grids.emplace_back("very distorted", iQuads(iEven(0, 1, 30), iEven(0, 1, 30), .45));
  // A pentagon with a point in the middle of a side, as beside two smaller cells, and a triangle.
  grids.emplace_back(
    "a point on a side",
    XmUGrid::New({{0, 0, 0}, {2, 0, 0}, {2, 1, 0}, {2, 2, 0}, {0, 2, 0}, {4, 1, 0}},
                 {XMU_POLYGON, 5, 0, 1, 2, 3, 4, XMU_TRIANGLE, 3, 1, 5, 2}));
  for (const NamedGrid& grid : grids)
  {
    const XmCellIndex2d index(grid.second);
    TSM_ASSERT_EQUALS(grid.first, iNarrowestTriangleOf(*grid.second, VecInt()),
                      iNarrowestTriangleOf(*grid.second, index.ExtremeCells()));
  }
} // XmCellIndex2dUnitTests::testExtremeCellsHoldTheNarrowestTriangleOfAnyGrid
//------------------------------------------------------------------------------
/// \brief A cell of more than four points is cut only if three of them are in a narrower strip.
//------------------------------------------------------------------------------
void XmCellIndex2dUnitTests::testCellOfManyPointsCouldBeNarrower()
{
  const double nan = std::numeric_limits<double>::quiet_NaN();
  // The closest three are 20 apart in x, and in y 10, or 12 without the third point's.
  const VecPt3d wide = {{0, 10, 0}, {10, 0, 0}, {30, 1, 0}, {40, 12, 0}, {20, 30, 0}};
  VecPt3d turned; // the same with x for y
  for (const Pt3d& pt : wide)
    turned.emplace_back(pt.y, pt.x, 0);
  VecPt3d missing = wide;
  missing[2].y = nan;

  const VecInt cell = {XMU_POLYGON, 5, 0, 1, 2, 3, 4};
  const std::vector<std::pair<NamedGrid, double>> cases = {
    {{"narrowest in y", XmUGrid::New(wide, cell)}, 10},
    {{"narrowest in x", XmUGrid::New(turned, cell)}, 10},
    {{"a y that is not a number", XmUGrid::New(missing, cell)}, 12}};
  for (const auto& test : cases)
  {
    CellTriangles triangles(*test.first.second);
    TSM_ASSERT(test.first.first, !triangles.CouldBeNarrower(0, test.second));
    TSM_ASSERT(test.first.first, triangles.CouldBeNarrower(0, test.second + .5));
  }
} // XmCellIndex2dUnitTests::testCellOfManyPointsCouldBeNarrower
//------------------------------------------------------------------------------
/// \brief The narrowest triangle is found without cutting more than a few cells.
//------------------------------------------------------------------------------
void XmCellIndex2dUnitTests::testFewCellsAreCutToFindTheNarrowestTriangle()
{
  g_cellsCut = 0;
  const XmCellIndex2d even(iQuads(iEven(0, 1, 101), iEven(0, 1, 101)));
  even.ExtremeCells();
  TS_ASSERT_LESS_THAN(g_cellsCut, 6); // the narrowest and outermost; no other could be narrower
  const double angle = XM_PI / 7;
  std::shared_ptr<XmUGrid> squares = iQuads(iEven(0, 1, 101), iEven(0, 1, 101));
  VecPt3d turned;
  for (const Pt3d& pt : squares->GetLocations())
    turned.emplace_back(512345.25 + pt.x * cos(angle) - pt.y * sin(angle),
                        4623456.5 + pt.x * sin(angle) + pt.y * cos(angle), 0);
  const std::vector<NamedGrid> grids = {
    {"turned", XmUGrid::New(turned, squares->GetCellstream())},
    {"distorted", iQuads(iEven(0, 1, 101), iEven(0, 1, 101), .3)}};
  for (const NamedGrid& grid : grids)
  {
    g_cellsCut = 0;
    const XmCellIndex2d index(grid.second);
    index.ExtremeCells();
    TSM_ASSERT(grid.first, g_cellsCut > 0);
    TSM_ASSERT_LESS_THAN(grid.first, g_cellsCut, 500); // of the 10,000
  }
} // XmCellIndex2dUnitTests::testFewCellsAreCutToFindTheNarrowestTriangle
//------------------------------------------------------------------------------
/// \brief No cell is cut until the extreme ones are asked for, and none again after that.
///
/// Every cell here has a point on a side, so all of them are cut to find the narrowest triangle.
/// Looking a point up needs none of that.
//------------------------------------------------------------------------------
void XmCellIndex2dUnitTests::testCellsAreCutOnlyWhenTheExtremeOnesAreAskedFor()
{
  const int cellCount = 100;
  VecPt3d points;
  VecInt cellstream;
  for (int i = 0; i < cellCount; ++i)
  {
    const double x = 2.0 * i;
    points.insert(points.end(),
                  {{x, 0, 0}, {x + 1, 0, 0}, {x + 1, .5, 0}, {x + 1, 1, 0}, {x, 1, 0}});
    const int pt = 5 * i;
    cellstream.insert(cellstream.end(), {XMU_POLYGON, 5, pt, pt + 1, pt + 2, pt + 3, pt + 4});
  }
  g_cellsCut = 0;
  const XmCellIndex2d index(XmUGrid::New(points, cellstream));
  VecInt cells;
  index.CellsAtPoint({.5, .5, 0}, cells);
  TS_ASSERT_EQUALS(VecInt({0}), cells);
  TS_ASSERT_EQUALS(int64_t(0), g_cellsCut);

  const VecInt extremes = index.ExtremeCells();
  TS_ASSERT(g_cellsCut >= cellCount);
  g_cellsCut = 0;
  TS_ASSERT_EQUALS(extremes, index.ExtremeCells());
  TS_ASSERT_EQUALS(int64_t(0), g_cellsCut);
} // XmCellIndex2dUnitTests::testCellsAreCutOnlyWhenTheExtremeOnesAreAskedFor
//------------------------------------------------------------------------------
/// \brief A coordinate at infinity does not ask for more bins than there is memory for.
//------------------------------------------------------------------------------
void XmCellIndex2dUnitTests::testEndlessLineOfCellsTakesOneBin()
{
  const double far = std::numeric_limits<double>::infinity();
  const XmCellIndex2d index(XmUGrid::New({{0, 0, 0}, {1, 0, 0}, {2, 0, 0}, {far, 0, 0}},
                                         {XMU_TRIANGLE, 3, 0, 1, 2, XMU_TRIANGLE, 3, 1, 2, 3}));
  VecInt cells;
  index.CellsAtPoint({1.5, 0, 0}, cells);
  TS_ASSERT_EQUALS(VecInt({0, 1}), cells);
  // A cell of three points is a triangle however flat it is. These reach farthest west and east.
  TS_ASSERT_EQUALS(VecInt({0, 1}), index.ExtremeCells());
} // XmCellIndex2dUnitTests::testEndlessLineOfCellsTakesOneBin
//------------------------------------------------------------------------------
/// \brief Cells that all cover the same ground are all found, with no bins past counting.
//------------------------------------------------------------------------------
void XmCellIndex2dUnitTests::testOverlappingCellsAreAllFound()
{
  const int copies = 2000;
  const VecPt3d points = {{0, 0, 0}, {1, 0, 0}, {1, 1, 0}, {0, 1, 0}};
  VecInt cellstream, expected;
  for (int i = 0; i < copies; ++i)
  {
    cellstream.insert(cellstream.end(), {XMU_QUAD, 4, 0, 1, 2, 3});
    expected.push_back(i);
  }
  const XmCellIndex2d index(XmUGrid::New(points, cellstream));
  VecInt cells;
  index.CellsAtPoint({.3, .7, 0}, cells);
  TS_ASSERT_EQUALS(expected, cells);
  index.CellsAlongSegment({.3, .7, 0}, {.9, .1, 0}, cells);
  TS_ASSERT_EQUALS(expected, cells);
} // XmCellIndex2dUnitTests::testOverlappingCellsAreAllFound

#endif
