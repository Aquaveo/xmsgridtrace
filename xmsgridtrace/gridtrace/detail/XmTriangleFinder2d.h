#pragma once
//------------------------------------------------------------------------------
/// \file
/// \brief Finds the triangle of an XmUGrid's 2D cells that a point is in.
/// \ingroup gridtrace
/// \copyright (C) Copyright Aquaveo 2026. Distributed under FreeBSD License
/// (See accompanying file LICENSE or https://aquaveo.com/bsd/license.txt)
//------------------------------------------------------------------------------

//----- Included files ---------------------------------------------------------

// 3. Standard library headers
#include <array>
#include <memory>
#include <vector>

// 4. External library headers

// 5. Shared headers
#include <xmscore/points/ptsfwd.h>
#include <xmscore/stl/vector.h>
#include <xmsextractor/extractor/XmUGrid2dDataExtractor.h> // DataLocationEnum

// 6. Non-shared headers

//----- Namespace declaration --------------------------------------------------

namespace xms
{
//----- Forward declarations ---------------------------------------------------
class XmCellIndex2d;
class XmUGrid;

//----- Structs / Classes ------------------------------------------------------

////////////////////////////////////////////////////////////////////////////////
/// \brief Where a point is in a triangle of one of a grid's cells.
struct XmTrianglePlace
{
  int m_cellIdx = -1; ///< The cell
  /// The triangle's points. One past the last of the grid's own stands for the centroid of the
  /// cell: the number of points in the grid, plus the cell.
  std::array<int, 3> m_ptIdxs = {-1, -1, -1};
  std::array<double, 3> m_weights = {0, 0, 0}; ///< How much each of them counts at the point
  double m_z = 0;                              ///< The z of the triangle at the point
}; // XmTrianglePlace

////////////////////////////////////////////////////////////////////////////////
/// \brief Finds the triangle of an XmUGrid's 2D cells that a point is in.
class XmTriangleFinder2d
{
public:
  XmTriangleFinder2d(std::shared_ptr<const XmUGrid> a_ugrid,
                     std::shared_ptr<const XmCellIndex2d> a_index,
                     DataLocationEnum a_dataLoc);
  ~XmTriangleFinder2d();
  XmTriangleFinder2d(const XmTriangleFinder2d&) = delete;
  XmTriangleFinder2d& operator=(const XmTriangleFinder2d&) = delete;
  XmTriangleFinder2d(XmTriangleFinder2d&&) = delete;
  XmTriangleFinder2d& operator=(XmTriangleFinder2d&&) = delete;

  bool Find(const Pt3d& a_pt, const std::vector<char>& a_cellActive, XmTrianglePlace& a_place);
  void AddTriangles(int a_cellIdx, VecInt& a_corners);

private:
  class Triangles;

  bool FindInCell(int a_cellIdx, const Pt3d& a_pt, bool a_exactly, XmTrianglePlace& a_place);

  std::shared_ptr<const XmCellIndex2d> m_index; ///< Finds the cells near a point
  std::unique_ptr<Triangles> m_triangles;       ///< The triangles of the cells looked at so far
  VecInt m_nearCells; ///< The cells near a point; kept to reuse its memory
}; // XmTriangleFinder2d

} // namespace xms
