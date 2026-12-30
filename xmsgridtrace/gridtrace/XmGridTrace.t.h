#pragma once
//------------------------------------------------------------------------------
/// \file
/// \ingroup GridTrace
/// \copyright (C) Copyright Aquaveo 2018. Distributed under FreeBSD License
/// (See accompanying file LICENSE or https://aqaveo.com/bsd/license.txt)
//------------------------------------------------------------------------------

#ifdef CXX_TEST

// 3. Standard Library Headers

// 4. External Library Headers
#include <cxxtest/TestSuite.h>

// 5. Shared Headers

// 6. Non-shared Headers

////////////////////////////////////////////////////////////////////////////////
class XmGridTraceUnitTests : public CxxTest::TestSuite
{
public:
  void testBasicTracePoint();
  void testMaxChangeDistance();
  void testSmallScalarsTracePoint();
  void testStrongDirectionChange();
  void testMaxTracingTime();
  void testMaxTracingDistance();
  void testStartOutOfCell();
  void testDotProduct();
  void testBeyondTimestep();
  void testBeforeTimestep();
  void testVectorMultiplier();
  void testMultiCell();
  void testMaxChangeVelocity();
  void testUniqueTimeSteps();
  void testInactiveCell();
  void testStartInactiveCell();
  void testTutorial();
  void testTimeVaryingFieldChangesPath();
  void testBatchMatchesSerialTracePoint();
  void testSeedMagnitudesReportTheField();
  void testTracesContinueAcrossTimeSteps();
  void testRedundantContinueDoesNotStallTrace();
  void testSeedReleasedAfterWindowWaitsThenTraces();
  void testDataLocationChangeIsNotShared();
  void testActivityLocationChangeIsNotShared();
  void testLeavingStepUsesOnlyNearbyCells();
  void testLeavingStepCountsPointsOutsideTheCells();
  void testLaterLeavingStepsRepeatNoComplaints();
  void testLeavingStepUsesTheTrianglesOfTheLookup();
  void testNearbyCellsCutAStepWhereTheWholeGridDoes();
  void testFieldIsWhatTheWholeGridsExtractorGives();
  void testTimeStepOfTheWrongSizeIsRefused();
  void testSampleVectorsReportsTheFieldWithoutTracing();
  void testSampleVectorsBlendsBetweenTimeSteps();
  void testSampleVectorsNeedsTwoTimeSteps();
  void testSampleVectorsKeepsOnlyTraceableSeeds();
  void testInitialDeltaTimeIsDerivedByDefault();
  void testSlowSteadyFieldTraces();
  void testColdStartOnWideWindowTraces();
  void testStillSteadyFieldStopsTrace();
  void testPassingCalmWaitsInsteadOfStopping();
  void testReversalBetweenStepsDependsOnMinDeltaTime();
  void testPeakSpeedIgnoresInactivePoints();
  void testPeakSpeedIgnoresInactiveCells();
  void testPeakSpeedIgnoresVectorsThatAreNotSpeeds();
  void testPeakSpeedIgnoresPointsInNoCell();
  void testCellActivityStaysInsideAShortBitset();
  void testSeedReleasedAtWindowEndDerivesItsFirstStep();
  void testIndexSeedsStartAtPoints();
  void testIndexSeedsStartAtCellMeans();
  void testIndexSeedsRefuseABadBatch();
  void testIndexSeedActivityIsJudgedByIndex();
  void testIndexSeedActivityFollowsTheLoadedSteps();
  void testCellFieldPathsLieOnTheCentroidFan();
  void testPointFieldPathsTakeZFromThePoints();
  void testMaxDistanceEndLiesOnTheSurface();
  void testSurfaceZWhenStepsDoNotShareATriangulation();
  void testStillEndLiesOnTheSurface();
  void testLeftGridCoastsAtTheCrossingZ();
  void testLeavingTheGridContinuesItsLastStep();
  void testCoastingTraceWaitsForTheNextTimeStep();
  void testCoastingTraceSpendsItsDistanceAcrossTimeSteps();
  void testSeedOnTheBoundaryCoastsFromIt();
  void testCalmAtTheCrossingDoesNotStopTheCoast();
  void testDryCellOnTheBoundaryStopsTheTrace();
  void testLeavingAcrossAGapCoastsFromWhereItLeft();
  void testSeedOnADryCellsEdgeStopsThere();
  void testReachingAnIslandCoastsAcrossIt();
  void testStillParticleHoldsAtTheBoundary();
  void testCrossingStepThatSplitsFollowsTheField();
  void testDistanceBudgetSpentBeforeTheBoundary();
  void testTraceBenchmark();

}; // XmGridTraceUnitTests

#endif
