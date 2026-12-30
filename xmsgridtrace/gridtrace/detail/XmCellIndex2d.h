#pragma once
//------------------------------------------------------------------------------
/// \file
/// \brief Finds the 2D cells of an XmUGrid near a point or along a segment.
/// \ingroup gridtrace
/// \copyright (C) Copyright Aquaveo 2026. Distributed under FreeBSD License
/// (See accompanying file LICENSE or https://aquaveo.com/bsd/license.txt)
//------------------------------------------------------------------------------

//----- Included files ---------------------------------------------------------

// 3. Standard library headers
#include <memory>
#include <optional>

// 4. External library headers

// 5. Shared headers
#include <xmscore/points/ptsfwd.h>
#include <xmscore/stl/vector.h>

// 6. Non-shared headers

//----- Namespace declaration --------------------------------------------------

namespace xms
{
//----- Forward declarations ---------------------------------------------------
class XmUGrid;

//----- Structs / Classes ------------------------------------------------------

////////////////////////////////////////////////////////////////////////////////
/// \brief Finds the 2D cells of an XmUGrid near a point or along a segment.
class XmCellIndex2d
{
public:
  explicit XmCellIndex2d(std::shared_ptr<const XmUGrid> a_ugrid);
  ~XmCellIndex2d();
  XmCellIndex2d(const XmCellIndex2d&) = delete;
  XmCellIndex2d& operator=(const XmCellIndex2d&) = delete;
  XmCellIndex2d(XmCellIndex2d&&) = delete;
  XmCellIndex2d& operator=(XmCellIndex2d&&) = delete;

  void CellsAtPoint(const Pt3d& a_pt, VecInt& a_cells) const;
  void CellsAlongSegment(const Pt3d& a_pt0, const Pt3d& a_pt1, VecInt& a_cells) const;
  const VecInt& ExtremeCells() const;
  const VecInt& ExtremePoints() const;
  double BoxTolerance() const;

private:
  class CellBoxes;
  class Bins;

  std::shared_ptr<const XmUGrid> m_ugrid;   ///< The grid, held for the cells' points
  std::unique_ptr<const CellBoxes> m_boxes; ///< Works out any cell's box
  std::unique_ptr<const Bins> m_bins;       ///< The cells, by where they are
  double m_boxTolerance = 0;                ///< How far each side of a cell's box is moved out
  double m_segmentPad = 0;                  ///< How near a segment a cell's box counts as on it
  VecInt m_extremePoints; ///< The outermost points, whether or not a cell uses them
  /// The outermost cells and the one with the narrowest triangle, once they have been asked for
  mutable std::optional<VecInt> m_extremeCells;
}; // XmCellIndex2d

} // namespace xms
