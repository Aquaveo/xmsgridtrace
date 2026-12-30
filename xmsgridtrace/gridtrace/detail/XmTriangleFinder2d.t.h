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
/// \brief Class for testing XmTriangleFinder2d.
class XmTriangleFinder2dUnitTests : public CxxTest::TestSuite
{
public:
  void testFindsWhatTheWholeGridsTrianglesDo();
  void testOnlyCellsLookedAtAreCutIntoTriangles();
  void testAddsTheTrianglesThatPointsAreFoundIn();
  void testPointOnASharedEdgeIsInTheFirstActiveCell();
  void testCellThatCoversAPointIsTakenOverOneThatAlmostDoes();
  void testPointJustPastTheGridIsFound();
  void testCentroidIsThePointPastTheGrids();
  void testNotANumberIsNotFound();
};
#endif
