#pragma once
//------------------------------------------------------------------------------
/// \file
/// \ingroup gridtrace
/// \copyright (C) Copyright Aquaveo 2026. Distributed under FreeBSD License
/// (See accompanying file LICENSE or https://aquaveo.com/bsd/license.txt)
//------------------------------------------------------------------------------

#ifdef CXX_TEST

// 3. Standard Library Headers

// 4. External Library Headers
#include <cxxtest/TestSuite.h>

// 5. Shared Headers

// 6. Non-shared Headers

////////////////////////////////////////////////////////////////////////////////
/// \brief Class for testing XmCellIndex2d.
class XmCellIndex2dUnitTests : public CxxTest::TestSuite
{
public:
  void testCellsAtPointMatchesEveryCellsBox();
  void testCellsAlongSegmentMatchesEveryCellsBox();
  void testCellsAlongSegmentsWorkedByHand();
  void testSegmentWithAnEndAtInfinity();
  void testPointOnASharedEdgeFindsBothCells();
  void testOnlyTwoDimensionalCellsAreFound();
  void testGridWithNoCellsFindsNone();
  void testNotANumberIsNotFound();
  void testGradedMeshLooksAtFewCells();
  void testLongSegmentLooksOnlyAlongItself();
  void testExtremeCells();
  void testExtremePoints();
  void testExtremeCellsHoldTheNarrowestTriangle();
  void testFlatCellsAreNotExtremeCells();
  void testExtremeCellsHoldTheNarrowestTriangleOfAnyGrid();
  void testCellOfManyPointsCouldBeNarrower();
  void testFewCellsAreCutToFindTheNarrowestTriangle();
  void testCellsAreCutOnlyWhenTheExtremeOnesAreAskedFor();
  void testEndlessLineOfCellsTakesOneBin();
  void testOverlappingCellsAreAllFound();
};
#endif
