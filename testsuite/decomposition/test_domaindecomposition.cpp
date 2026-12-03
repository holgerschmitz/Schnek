/*
 *  test_domaindecomposition.cpp
 *
 *  Created on: 3 Dec 2024
 *  Author: Holger Schmitz (holger@notjustphysics.com)
 */

#include "../utility.hpp"

#include <decomposition/domaindecomposition.hpp>

#include "mock_domain_decomposition.hpp"
#include <grid/grid.hpp>
#include <grid/field.hpp>

#include <boost/test/unit_test.hpp>

#include <array>
#include <vector>

//
// run only these tests:
// ./schnek_tests --log_level=test_suite --run_test=domain_decomposition

using schnek::test::MockDomainDecomposition;

namespace {
  struct ContextParticle {
      std::array<double, 1> position{};
      int id = 0;
  };

  struct ContextOtherParticle {
      std::array<double, 1> position{};
      int id = 0;
  };

  using ContextParticleAccessor = schnek::MemberPositionAccessor<&ContextParticle::position>;
  using ContextOtherParticleAccessor = schnek::MemberPositionAccessor<&ContextOtherParticle::position>;
}  // namespace

BOOST_AUTO_TEST_SUITE( domain_decomposition )

BOOST_AUTO_TEST_CASE( stale_grid_contexts_are_rejected_after_layout_change )
{
  using GridType = schnek::Grid<double, 2>;
  using ProjectedGridType = schnek::Grid<double, 1>;
  using RangeType = schnek::Range<ptrdiff_t, 2>;
  using ProjectedRangeType = schnek::Range<ptrdiff_t, 1>;
  using DomainType = schnek::Range<double, 2>;
  using IndexType = schnek::Array<ptrdiff_t, 2>;
  using DomainLimitType = schnek::Array<double, 2>;

  MockDomainDecomposition<2> decomposition;
  const RangeType range(IndexType(0, 0), IndexType(7, 7));
  const DomainType domain(DomainLimitType(0.0, 0.0), DomainLimitType(1.0, 1.0));
  decomposition.setGlobalRange(range);
  decomposition.setGlobalDomain(domain);

  schnek::GridFactory<GridType> factory;
  const auto registration = decomposition.registerField(factory);
  auto preAddContext = decomposition.getGridContext({registration});
  decomposition.testAddLocalRange(range, domain);
  BOOST_CHECK_THROW(preAddContext.forEach([](const RangeType &, GridType &) {}), schnek::ScheckException);
  auto staleContext = decomposition.getGridContext({registration});

  schnek::GridFactory<ProjectedGridType> projectedFactory;
  const auto projectedRegistration = decomposition.registerProjection(
      projectedFactory, std::array<size_t, 1>{0}
  );
  auto staleProjectedContext = decomposition.getProjectedGridContext<1>({projectedRegistration});
  auto staleCellContext = decomposition.getGridContext({registration});
  decomposition.testClearLocalRanges();

  BOOST_CHECK_THROW(
      staleContext.forEach([](const RangeType &, GridType &) {}), schnek::ScheckException
  );
  BOOST_CHECK_THROW(
      staleProjectedContext.forEach([](const ProjectedRangeType &, ProjectedGridType &) {}),
      schnek::ScheckException
  );
  BOOST_CHECK_THROW(
      staleCellContext.forEachCell<GridType>([](const GridType::IndexType &, auto &) {}),
      schnek::ScheckException
  );

  decomposition.testAddLocalRange(range, domain);
  auto freshContext = decomposition.getGridContext({registration});
  int calls = 0;
  freshContext.forEach([&](const RangeType &, GridType &) { ++calls; });
  BOOST_CHECK_EQUAL(calls, 1);

  auto freshProjectedContext = decomposition.getProjectedGridContext<1>({projectedRegistration});
  freshProjectedContext.forEach([&](const ProjectedRangeType &, ProjectedGridType &) { ++calls; });
  auto freshCellContext = decomposition.getGridContext({registration});
  freshCellContext.forEachCell<GridType>([](const GridType::IndexType &, auto &) {});
  BOOST_CHECK_EQUAL(calls, 2);
}

// ==========================================================================
// Basic grid registration tests
// ==========================================================================

BOOST_AUTO_TEST_CASE( register_single_grid_1d )
{
  using GridType = schnek::Grid<double, 1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;
  using DomainType = schnek::Range<double, 1>;
  using IndexType = schnek::Array<ptrdiff_t, 1>;
  using DomainLimitType = schnek::Array<double, 1>;

  MockDomainDecomposition<1> decomposition;

  // Set up global range and domain
  RangeType globalRange(IndexType(0), IndexType(100));
  DomainType globalDomain(DomainLimitType(0.0), DomainLimitType(10.0));
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);

  // Create a grid factory and register it
  schnek::GridFactory<GridType> factory;
  schnek::GridRegistration reg = decomposition.registerField(factory);

  // Check that registration has a valid id
  BOOST_CHECK_GE(reg.id, 0);
}

BOOST_AUTO_TEST_CASE( register_multiple_grids_2d )
{
  using GridType = schnek::Grid<double, 2>;
  using RangeType = schnek::Range<ptrdiff_t, 2>;
  using DomainType = schnek::Range<double, 2>;
  using IndexType = schnek::Array<ptrdiff_t, 2>;
  using DomainLimitType = schnek::Array<double, 2>;

  MockDomainDecomposition<2> decomposition;

  // Set up global range and domain
  RangeType globalRange(IndexType(0, 0), IndexType(100, 100));
  DomainType globalDomain(DomainLimitType(0.0, 0.0), DomainLimitType(10.0, 10.0));
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);

  // Create grid factories and register them
  schnek::GridFactory<GridType> factory1;
  schnek::GridFactory<GridType> factory2;
  schnek::GridRegistration reg1 = decomposition.registerField(factory1);
  schnek::GridRegistration reg2 = decomposition.registerField(factory2);

  // Check that registrations have valid and different ids
  BOOST_CHECK_GE(reg1.id, 0);
  BOOST_CHECK_GE(reg2.id, 0);
  BOOST_CHECK_NE(reg1.id, reg2.id);
}

BOOST_AUTO_TEST_CASE( registration_global_range_full_and_subrange )
{
  using GridType = schnek::Grid<double, 1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;
  using DomainType = schnek::Range<double, 1>;
  using IndexType = schnek::Array<ptrdiff_t, 1>;
  using DomainLimitType = schnek::Array<double, 1>;

  MockDomainDecomposition<1> decomposition;
  RangeType globalRange(IndexType(0), IndexType(14));
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(DomainType(DomainLimitType(0.0), DomainLimitType(15.0)));

  schnek::GridFactory<GridType> factory;
  RangeType subRange(IndexType(3), IndexType(9));
  schnek::GridRegistration full = decomposition.registerField(factory);
  schnek::GridRegistration sub = decomposition.registerField(factory, subRange);

  RangeType fullResult = decomposition.getRegistrationGlobalRange(full);
  BOOST_CHECK_EQUAL(fullResult.getLo()[0], 0);
  BOOST_CHECK_EQUAL(fullResult.getHi()[0], 14);

  RangeType subResult = decomposition.getRegistrationGlobalRange(sub);
  BOOST_CHECK_EQUAL(subResult.getLo()[0], 3);
  BOOST_CHECK_EQUAL(subResult.getHi()[0], 9);
}

#ifdef SCHNEK_HAVE_MPI
BOOST_AUTO_TEST_CASE( default_communicator_is_world )
{
  MockDomainDecomposition<1> decomposition;
  BOOST_CHECK(decomposition.getCommunicator() == MPI_COMM_WORLD);
}
#endif

BOOST_AUTO_TEST_CASE( register_subrange_intersections_1d )
{
  using FieldType = schnek::Field<double, 1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;
  using DomainType = schnek::Range<double, 1>;
  using IndexType = schnek::Array<ptrdiff_t, 1>;
  using DomainLimitType = schnek::Array<double, 1>;
  using StaggerType = typename FieldType::StaggerType;

  MockDomainDecomposition<1> decomposition;

  RangeType globalRange(IndexType(0), IndexType(14));
  DomainType globalDomain(DomainLimitType(0.0), DomainLimitType(15.0));
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);

  RangeType localRange1(IndexType(0), IndexType(4));
  DomainType localDomain1(DomainLimitType(0.0), DomainLimitType(5.0));
  decomposition.testAddLocalRange(localRange1, localDomain1);

  RangeType localRange2(IndexType(5), IndexType(9));
  DomainType localDomain2(DomainLimitType(5.0), DomainLimitType(10.0));
  decomposition.testAddLocalRange(localRange2, localDomain2);

  RangeType localRange3(IndexType(10), IndexType(14));
  DomainType localDomain3(DomainLimitType(10.0), DomainLimitType(15.0));
  decomposition.testAddLocalRange(localRange3, localDomain3);

  RangeType subRange(IndexType(2), IndexType(7));

  StaggerType noStagger(false);
  schnek::GridFactory<FieldType> factory(noStagger, 0);
  schnek::GridRegistration reg = decomposition.registerField(factory, subRange);

  auto context = decomposition.getGridContext({reg});

  int callCount = 0;
  std::vector<RangeType> expectedRanges = {
      RangeType(IndexType(2), IndexType(4)),
      RangeType(IndexType(5), IndexType(7))
  };
  std::vector<DomainType> expectedDomains = {
      DomainType(DomainLimitType(2.0), DomainLimitType(5.0)),
      DomainType(DomainLimitType(5.0), DomainLimitType(8.0))
  };

  context.forEach([&](const RangeType &range, FieldType &field) {
    BOOST_REQUIRE_LT(callCount, static_cast<int>(expectedRanges.size()));

    const RangeType &expectedRange = expectedRanges[callCount];
    const DomainType &expectedDomain = expectedDomains[callCount];

    BOOST_CHECK_EQUAL(range.getLo()[0], expectedRange.getLo()[0]);
    BOOST_CHECK_EQUAL(range.getHi()[0], expectedRange.getHi()[0]);
    BOOST_CHECK_EQUAL(field.getLo()[0], expectedRange.getLo()[0]);
    BOOST_CHECK_EQUAL(field.getHi()[0], expectedRange.getHi()[0]);

    const DomainType &fieldDomain = field.getDomain();
    BOOST_CHECK_CLOSE(fieldDomain.getLo()[0], expectedDomain.getLo()[0], 1e-12);
    BOOST_CHECK_CLOSE(fieldDomain.getHi()[0], expectedDomain.getHi()[0], 1e-12);

    ++callCount;
  });

  BOOST_CHECK_EQUAL(callCount, 2);
}

BOOST_AUTO_TEST_CASE( register_subrange_no_overlap_skips_ranges )
{
  using GridType = schnek::Grid<double, 1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;
  using DomainType = schnek::Range<double, 1>;
  using IndexType = schnek::Array<ptrdiff_t, 1>;
  using DomainLimitType = schnek::Array<double, 1>;

  MockDomainDecomposition<1> decomposition;

  RangeType globalRange(IndexType(0), IndexType(9));
  DomainType globalDomain(DomainLimitType(0.0), DomainLimitType(10.0));
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);

  RangeType localRange1(IndexType(0), IndexType(4));
  DomainType localDomain1(DomainLimitType(0.0), DomainLimitType(5.0));
  decomposition.testAddLocalRange(localRange1, localDomain1);

  RangeType localRange2(IndexType(5), IndexType(9));
  DomainType localDomain2(DomainLimitType(5.0), DomainLimitType(10.0));
  decomposition.testAddLocalRange(localRange2, localDomain2);

  RangeType subRange(IndexType(20), IndexType(25));

  schnek::GridFactory<GridType> factory;
  schnek::GridRegistration reg = decomposition.registerField(factory, subRange);

  auto context = decomposition.getGridContext({reg});

  int callCount = 0;
  context.forEach([&](const RangeType &, GridType &) { ++callCount; });

  BOOST_CHECK_EQUAL(callCount, 0);
}

BOOST_AUTO_TEST_CASE( register_subrange_before_init )
{
  using FieldType = schnek::Field<double, 1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;
  using DomainType = schnek::Range<double, 1>;
  using IndexType = schnek::Array<ptrdiff_t, 1>;
  using DomainLimitType = schnek::Array<double, 1>;
  using StaggerType = typename FieldType::StaggerType;

  MockDomainDecomposition<1> decomposition;
  decomposition.setGlobalRange(RangeType(IndexType(0), IndexType(14)));
  decomposition.setGlobalDomain(DomainType(DomainLimitType(0.0), DomainLimitType(15.0)));

  StaggerType noStagger(false);
  schnek::GridFactory<FieldType> factory(noStagger, 0);
  const RangeType subRange(IndexType(2), IndexType(7));
  const RangeType outsideRange(IndexType(20), IndexType(25));
  const auto registration = decomposition.registerField(factory, subRange);
  const auto outsideRegistration = decomposition.registerField(factory, outsideRange);

  decomposition.init();

  auto context = decomposition.getGridContext({registration});
  int callCount = 0;
  context.forEach([&](const RangeType &range, FieldType &field) {
    ++callCount;
    BOOST_CHECK_EQUAL(range.getLo()[0], 2);
    BOOST_CHECK_EQUAL(range.getHi()[0], 7);
    BOOST_CHECK_EQUAL(field.getLo()[0], 2);
    BOOST_CHECK_EQUAL(field.getHi()[0], 7);
  });
  BOOST_CHECK_EQUAL(callCount, 1);

  auto outsideContext = decomposition.getGridContext({outsideRegistration});
  callCount = 0;
  outsideContext.forEach([&](const RangeType &, FieldType &) { ++callCount; });
  BOOST_CHECK_EQUAL(callCount, 0);
}

BOOST_AUTO_TEST_CASE( register_projection_1d_from_2d )
{
  using FullGridType = schnek::Grid<double, 2>;
  using ProjectedGridType = schnek::Grid<double, 1>;
  using RangeType = schnek::Range<ptrdiff_t, 2>;
  using DomainType = schnek::Range<double, 2>;
  using IndexType = schnek::Array<ptrdiff_t, 2>;
  using DomainLimitType = schnek::Array<double, 2>;

  MockDomainDecomposition<2> decomposition;

  RangeType globalRange(IndexType(0, 0), IndexType(9, 9));
  DomainType globalDomain(DomainLimitType(0.0, 0.0), DomainLimitType(10.0, 10.0));
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);

  RangeType localRange1(IndexType(0, 0), IndexType(4, 4));
  DomainType localDomain1(DomainLimitType(0.0, 0.0), DomainLimitType(5.0, 5.0));
  decomposition.testAddLocalRange(localRange1, localDomain1);

  RangeType localRange2(IndexType(0, 5), IndexType(4, 9));
  DomainType localDomain2(DomainLimitType(0.0, 5.0), DomainLimitType(5.0, 10.0));
  decomposition.testAddLocalRange(localRange2, localDomain2);

  schnek::GridFactory<FullGridType> fullFactory;
  auto fullReg = decomposition.registerField(fullFactory);

  schnek::GridFactory<ProjectedGridType> projectedFactory;
  auto projectedReg = decomposition.registerProjection(projectedFactory, {0});

  auto context = decomposition.getGridContext({fullReg, projectedReg});

  int callCount = 0;
  context.forEach([&](const RangeType &range, FullGridType &fullGrid, ProjectedGridType &projectedGrid) {
    ++callCount;

    BOOST_CHECK_EQUAL(fullGrid.getLo()[0], range.getLo()[0]);
    BOOST_CHECK_EQUAL(fullGrid.getLo()[1], range.getLo()[1]);
    BOOST_CHECK_EQUAL(fullGrid.getHi()[0], range.getHi()[0]);
    BOOST_CHECK_EQUAL(fullGrid.getHi()[1], range.getHi()[1]);

    BOOST_CHECK_EQUAL(projectedGrid.getLo()[0], range.getLo()[0]);
    BOOST_CHECK_EQUAL(projectedGrid.getHi()[0], range.getHi()[0]);
  });

  BOOST_CHECK_EQUAL(callCount, 2);
}

BOOST_AUTO_TEST_CASE( foreach_projection_3d_shared_overlap )
{
  using FullGridType = schnek::Grid<double, 3>;
  using ProjectedGridType = schnek::Grid<double, 1>;
  using RangeType = schnek::Range<ptrdiff_t, 3>;
  using DomainType = schnek::Range<double, 3>;
  using IndexType = schnek::Array<ptrdiff_t, 3>;
  using DomainLimitType = schnek::Array<double, 3>;

  MockDomainDecomposition<3> decomposition;

  RangeType globalRange(IndexType(0, 0, 0), IndexType(9, 9, 9));
  DomainType globalDomain(DomainLimitType(0.0, 0.0, 0.0), DomainLimitType(10.0, 10.0, 10.0));
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);

  RangeType localRange1(IndexType(0, 0, 0), IndexType(4, 2, 2));
  DomainType localDomain1(DomainLimitType(0.0, 0.0, 0.0), DomainLimitType(5.0, 3.0, 3.0));
  decomposition.testAddLocalRange(localRange1, localDomain1);

  RangeType localRange2(IndexType(2, 5, 5), IndexType(6, 7, 7));
  DomainType localDomain2(DomainLimitType(2.0, 5.0, 5.0), DomainLimitType(7.0, 8.0, 8.0));
  decomposition.testAddLocalRange(localRange2, localDomain2);

  schnek::GridFactory<FullGridType> fullFactory;
  auto fullReg = decomposition.registerField(fullFactory);

  schnek::GridFactory<ProjectedGridType> projectedFactory;
  auto projectedReg = decomposition.registerProjection(projectedFactory, {0});

  auto context = decomposition.getGridContext({fullReg, projectedReg});

  int callCount = 0;
  const ProjectedGridType *sharedGridPtr = nullptr;
  context.forEach([&](const RangeType &range, FullGridType &fullGrid, ProjectedGridType &projectedGrid) {
    ++callCount;

    BOOST_CHECK_EQUAL(fullGrid.getLo()[0], range.getLo()[0]);
    BOOST_CHECK_EQUAL(fullGrid.getLo()[1], range.getLo()[1]);
    BOOST_CHECK_EQUAL(fullGrid.getLo()[2], range.getLo()[2]);
    BOOST_CHECK_EQUAL(fullGrid.getHi()[0], range.getHi()[0]);
    BOOST_CHECK_EQUAL(fullGrid.getHi()[1], range.getHi()[1]);
    BOOST_CHECK_EQUAL(fullGrid.getHi()[2], range.getHi()[2]);

    if (!sharedGridPtr) {
      sharedGridPtr = &projectedGrid;
    } else {
      BOOST_CHECK_EQUAL(sharedGridPtr, &projectedGrid);
    }
  });

  BOOST_CHECK_EQUAL(callCount, 2);
}

BOOST_AUTO_TEST_CASE( foreach_projection_first_argument_2d )
{
  using FullGridType = schnek::Grid<double, 2>;
  using ProjectedGridType = schnek::Grid<double, 1>;
  using RangeType = schnek::Range<ptrdiff_t, 2>;
  using DomainType = schnek::Range<double, 2>;
  using IndexType = schnek::Array<ptrdiff_t, 2>;
  using DomainLimitType = schnek::Array<double, 2>;

  MockDomainDecomposition<2> decomposition;

  RangeType globalRange(IndexType(0, 0), IndexType(9, 9));
  DomainType globalDomain(DomainLimitType(0.0, 0.0), DomainLimitType(10.0, 10.0));
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);

  RangeType localRange1(IndexType(0, 0), IndexType(4, 7));
  DomainType localDomain1(DomainLimitType(0.0, 0.0), DomainLimitType(5.0, 8.0));
  decomposition.testAddLocalRange(localRange1, localDomain1);

  schnek::GridFactory<FullGridType> fullFactory;
  auto fullReg = decomposition.registerField(fullFactory);

  schnek::GridFactory<ProjectedGridType> projectedFactory;
  auto projectedReg = decomposition.registerProjection(projectedFactory, {0});

  auto context = decomposition.getGridContext({projectedReg, fullReg});

  int callCount = 0;
  context.forEach([&](const RangeType &range, ProjectedGridType &projectedGrid, FullGridType &fullGrid) {
    ++callCount;
    BOOST_CHECK_EQUAL(range.getLo()[0], localRange1.getLo()[0]);
    BOOST_CHECK_EQUAL(range.getLo()[1], localRange1.getLo()[1]);
    BOOST_CHECK_EQUAL(range.getHi()[0], localRange1.getHi()[0]);
    BOOST_CHECK_EQUAL(range.getHi()[1], localRange1.getHi()[1]);

    BOOST_CHECK_EQUAL(fullGrid.getLo()[0], localRange1.getLo()[0]);
    BOOST_CHECK_EQUAL(fullGrid.getLo()[1], localRange1.getLo()[1]);
    BOOST_CHECK_EQUAL(fullGrid.getHi()[0], localRange1.getHi()[0]);
    BOOST_CHECK_EQUAL(fullGrid.getHi()[1], localRange1.getHi()[1]);

    BOOST_CHECK_EQUAL(projectedGrid.getLo()[0], localRange1.getLo()[0]);
    BOOST_CHECK_EQUAL(projectedGrid.getHi()[0], localRange1.getHi()[0]);
  });

  BOOST_CHECK_EQUAL(callCount, 1);
}

BOOST_AUTO_TEST_CASE( register_projection_invalid_axes )
{
  using ProjectedGridType1 = schnek::Grid<double, 1>;
  using ProjectedGridType2 = schnek::Grid<double, 2>;
  using RangeType = schnek::Range<ptrdiff_t, 3>;
  using DomainType = schnek::Range<double, 3>;
  using IndexType = schnek::Array<ptrdiff_t, 3>;
  using DomainLimitType = schnek::Array<double, 3>;

  MockDomainDecomposition<3> decomposition;

  RangeType globalRange(IndexType(0, 0, 0), IndexType(9, 9, 9));
  DomainType globalDomain(DomainLimitType(0.0, 0.0, 0.0), DomainLimitType(10.0, 10.0, 10.0));
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);

  schnek::GridFactory<ProjectedGridType1> projectedFactory1;
  schnek::GridFactory<ProjectedGridType2> projectedFactory2;

  BOOST_CHECK_THROW(
      decomposition.registerProjection<ProjectedGridType1>(projectedFactory1, {3}),
      schnek::ScheckException
  );
  BOOST_CHECK_THROW(
      decomposition.registerProjection<ProjectedGridType2>(projectedFactory2, {0, 0}),
      schnek::ScheckException
  );
}

BOOST_AUTO_TEST_CASE( projection_add_local_range_updates_shared_grid )
{
  using FullGridType = schnek::Grid<double, 2>;
  using ProjectedGridType = schnek::Grid<double, 1>;
  using RangeType = schnek::Range<ptrdiff_t, 2>;
  using DomainType = schnek::Range<double, 2>;
  using IndexType = schnek::Array<ptrdiff_t, 2>;
  using DomainLimitType = schnek::Array<double, 2>;

  MockDomainDecomposition<2> decomposition;

  RangeType globalRange(IndexType(0, 0), IndexType(9, 9));
  DomainType globalDomain(DomainLimitType(0.0, 0.0), DomainLimitType(10.0, 10.0));
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);

  RangeType localRange1(IndexType(0, 0), IndexType(4, 4));
  DomainType localDomain1(DomainLimitType(0.0, 0.0), DomainLimitType(5.0, 5.0));
  decomposition.testAddLocalRange(localRange1, localDomain1);

  schnek::GridFactory<FullGridType> fullFactory;
  auto fullReg = decomposition.registerField(fullFactory);

  schnek::GridFactory<ProjectedGridType> projectedFactory;
  auto projectedReg = decomposition.registerProjection<ProjectedGridType>(projectedFactory, {0});

  RangeType localRange2(IndexType(6, 5), IndexType(8, 9));
  DomainType localDomain2(DomainLimitType(6.0, 5.0), DomainLimitType(9.0, 10.0));
  decomposition.testAddLocalRange(localRange2, localDomain2);

  auto context = decomposition.getGridContext({
      MockDomainDecomposition<2>::RegistrationVariant{fullReg},
      MockDomainDecomposition<2>::RegistrationVariant{projectedReg}
  });

  int callCount = 0;
  const ProjectedGridType *sharedGridPtr = nullptr;
  context.forEach([&](const RangeType &range, FullGridType &fullGrid, ProjectedGridType &projectedGrid) {
    ++callCount;

    if (!sharedGridPtr) {
      sharedGridPtr = &projectedGrid;
    } else {
      BOOST_CHECK_EQUAL(sharedGridPtr, &projectedGrid);
    }

    BOOST_CHECK_EQUAL(fullGrid.getLo()[0], range.getLo()[0]);
    BOOST_CHECK_EQUAL(fullGrid.getLo()[1], range.getLo()[1]);
    BOOST_CHECK_EQUAL(fullGrid.getHi()[0], range.getHi()[0]);
    BOOST_CHECK_EQUAL(fullGrid.getHi()[1], range.getHi()[1]);
  });

  BOOST_CHECK_EQUAL(callCount, 2);

  BOOST_CHECK_EQUAL(sharedGridPtr->getLo()[0], localRange1.getLo()[0]);
  BOOST_CHECK_EQUAL(sharedGridPtr->getHi()[0], localRange2.getHi()[0]);
}

BOOST_AUTO_TEST_CASE( projected_grid_cannot_expand_after_context_use )
{
  using ProjectedGridType = schnek::Grid<double, 1>;
  using RangeType = schnek::Range<ptrdiff_t, 2>;
  using DomainType = schnek::Range<double, 2>;
  using IndexType = schnek::Array<ptrdiff_t, 2>;
  using DomainLimitType = schnek::Array<double, 2>;

  MockDomainDecomposition<2> decomposition;
  decomposition.setGlobalRange(RangeType(IndexType(0, 0), IndexType(9, 9)));
  decomposition.setGlobalDomain(DomainType(DomainLimitType(0.0, 0.0), DomainLimitType(10.0, 10.0)));

  decomposition.testAddLocalRange(
      RangeType(IndexType(0, 0), IndexType(4, 4)), DomainType(DomainLimitType(0.0, 0.0), DomainLimitType(5.0, 5.0))
  );
  schnek::GridFactory<ProjectedGridType> projectedFactory;
  const auto projectedRegistration = decomposition.registerProjection(projectedFactory, {0});

  auto context = decomposition.getProjectedGridContext<1>({projectedRegistration});

  BOOST_CHECK_THROW(
      decomposition.testAddLocalRange(
          RangeType(IndexType(6, 5), IndexType(8, 9)), DomainType(DomainLimitType(6.0, 5.0), DomainLimitType(9.0, 10.0))
      ),
      schnek::ScheckException
  );

  int callCount = 0;
  context.forEach([&](const schnek::Range<ptrdiff_t, 1> &, ProjectedGridType &) { ++callCount; });
  BOOST_CHECK_EQUAL(callCount, 1);
}

BOOST_AUTO_TEST_CASE( projected_grid_context_unique_ranges )
{
  using ProjectedGridType = schnek::Grid<double, 1>;
  using RangeType = schnek::Range<ptrdiff_t, 2>;
  using ProjectedRangeType = schnek::Range<ptrdiff_t, 1>;
  using DomainType = schnek::Range<double, 2>;
  using IndexType = schnek::Array<ptrdiff_t, 2>;
  using DomainLimitType = schnek::Array<double, 2>;

  MockDomainDecomposition<2> decomposition;

  RangeType globalRange(IndexType(0, 0), IndexType(9, 9));
  DomainType globalDomain(DomainLimitType(0.0, 0.0), DomainLimitType(10.0, 10.0));
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);

  RangeType localRange1(IndexType(0, 0), IndexType(4, 4));
  DomainType localDomain1(DomainLimitType(0.0, 0.0), DomainLimitType(5.0, 5.0));
  decomposition.testAddLocalRange(localRange1, localDomain1);

  RangeType localRange2(IndexType(0, 5), IndexType(4, 9));
  DomainType localDomain2(DomainLimitType(0.0, 5.0), DomainLimitType(5.0, 10.0));
  decomposition.testAddLocalRange(localRange2, localDomain2);

  schnek::GridFactory<ProjectedGridType> projectedFactory1;
  schnek::GridFactory<ProjectedGridType> projectedFactory2;

  auto projectedReg1 = decomposition.registerProjection<ProjectedGridType>(projectedFactory1, {0});
  auto projectedReg2 = decomposition.registerProjection<ProjectedGridType>(projectedFactory2, {0});

  auto context = decomposition.getProjectedGridContext<1>({projectedReg1, projectedReg2});

  int callCount = 0;
  ProjectedRangeType observedRange;
  context.forEach([&](const ProjectedRangeType &range, ProjectedGridType &grid1, ProjectedGridType &grid2) {
    ++callCount;
    observedRange = range;
    BOOST_CHECK_EQUAL(grid1.getLo()[0], range.getLo()[0]);
    BOOST_CHECK_EQUAL(grid1.getHi()[0], range.getHi()[0]);
    BOOST_CHECK_EQUAL(grid2.getLo()[0], range.getLo()[0]);
    BOOST_CHECK_EQUAL(grid2.getHi()[0], range.getHi()[0]);
  });

  BOOST_CHECK_EQUAL(callCount, 1);
  BOOST_CHECK_EQUAL(observedRange.getLo()[0], localRange1.getLo()[0]);
  BOOST_CHECK_EQUAL(observedRange.getHi()[0], localRange1.getHi()[0]);
}

// ==========================================================================
// Grid context and forEach tests
// ==========================================================================

BOOST_AUTO_TEST_CASE( foreach_single_range_single_grid_1d )
{
  using GridType = schnek::Grid<double, 1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;
  using DomainType = schnek::Range<double, 1>;
  using IndexType = schnek::Array<ptrdiff_t, 1>;
  using DomainLimitType = schnek::Array<double, 1>;

  MockDomainDecomposition<1> decomposition;

  // Set up global range and domain
  RangeType globalRange(IndexType(0), IndexType(100));
  DomainType globalDomain(DomainLimitType(0.0), DomainLimitType(10.0));
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);

  // Add a local range
  RangeType localRange(IndexType(0), IndexType(50));
  DomainType localDomain(DomainLimitType(0.0), DomainLimitType(5.0));
  decomposition.testAddLocalRange(localRange, localDomain);

  // Create a grid factory and register it
  schnek::GridFactory<GridType> factory;
  schnek::GridRegistration reg = decomposition.registerField(factory);

  // Get the grid context
  auto context = decomposition.getGridContext({reg});

  // Call forEach and verify it works
  int callCount = 0;
  context.forEach([&callCount, &localRange](const RangeType &range, GridType &grid) {
    callCount++;
    BOOST_CHECK_EQUAL(range.getLo()[0], localRange.getLo()[0]);
    BOOST_CHECK_EQUAL(range.getHi()[0], localRange.getHi()[0]);
    
    // Check grid dimensions match the range
    BOOST_CHECK_EQUAL(grid.getLo()[0], localRange.getLo()[0]);
    BOOST_CHECK_EQUAL(grid.getHi()[0], localRange.getHi()[0]);
  });

  BOOST_CHECK_EQUAL(callCount, 1);
}

BOOST_AUTO_TEST_CASE( foreach_multiple_ranges_single_grid_2d )
{
  using GridType = schnek::Grid<double, 2>;
  using RangeType = schnek::Range<ptrdiff_t, 2>;
  using DomainType = schnek::Range<double, 2>;
  using IndexType = schnek::Array<ptrdiff_t, 2>;
  using DomainLimitType = schnek::Array<double, 2>;

  MockDomainDecomposition<2> decomposition;

  // Set up global range and domain
  RangeType globalRange(IndexType(0, 0), IndexType(100, 100));
  DomainType globalDomain(DomainLimitType(0.0, 0.0), DomainLimitType(10.0, 10.0));
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);

  // Add multiple local ranges
  RangeType localRange1(IndexType(0, 0), IndexType(50, 50));
  DomainType localDomain1(DomainLimitType(0.0, 0.0), DomainLimitType(5.0, 5.0));
  decomposition.testAddLocalRange(localRange1, localDomain1);

  RangeType localRange2(IndexType(51, 0), IndexType(100, 50));
  DomainType localDomain2(DomainLimitType(5.1, 0.0), DomainLimitType(10.0, 5.0));
  decomposition.testAddLocalRange(localRange2, localDomain2);

  // Create a grid factory and register it
  schnek::GridFactory<GridType> factory;
  schnek::GridRegistration reg = decomposition.registerField(factory);

  // Get the grid context
  auto context = decomposition.getGridContext({reg});

  // Call forEach and verify it iterates over all ranges
  int callCount = 0;
  std::vector<RangeType> expectedRanges = {localRange1, localRange2};
  
  context.forEach([&callCount, &expectedRanges](const RangeType &range, GridType &grid) {
    BOOST_REQUIRE_LT(callCount, static_cast<int>(expectedRanges.size()));
    
    const RangeType &expected = expectedRanges[callCount];
    BOOST_CHECK_EQUAL(range.getLo()[0], expected.getLo()[0]);
    BOOST_CHECK_EQUAL(range.getLo()[1], expected.getLo()[1]);
    BOOST_CHECK_EQUAL(range.getHi()[0], expected.getHi()[0]);
    BOOST_CHECK_EQUAL(range.getHi()[1], expected.getHi()[1]);
    
    // Check grid dimensions match the range
    BOOST_CHECK_EQUAL(grid.getLo()[0], expected.getLo()[0]);
    BOOST_CHECK_EQUAL(grid.getLo()[1], expected.getLo()[1]);
    BOOST_CHECK_EQUAL(grid.getHi()[0], expected.getHi()[0]);
    BOOST_CHECK_EQUAL(grid.getHi()[1], expected.getHi()[1]);
    
    callCount++;
  });

  BOOST_CHECK_EQUAL(callCount, 2);
}

BOOST_AUTO_TEST_CASE( foreach_multiple_grids_2d )
{
  using GridType = schnek::Grid<double, 2>;
  using RangeType = schnek::Range<ptrdiff_t, 2>;
  using DomainType = schnek::Range<double, 2>;
  using IndexType = schnek::Array<ptrdiff_t, 2>;
  using DomainLimitType = schnek::Array<double, 2>;

  MockDomainDecomposition<2> decomposition;

  // Set up global range and domain
  RangeType globalRange(IndexType(0, 0), IndexType(100, 100));
  DomainType globalDomain(DomainLimitType(0.0, 0.0), DomainLimitType(10.0, 10.0));
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);

  // Add a local range first
  RangeType localRange(IndexType(0, 0), IndexType(50, 50));
  DomainType localDomain(DomainLimitType(0.0, 0.0), DomainLimitType(5.0, 5.0));
  decomposition.testAddLocalRange(localRange, localDomain);

  // Create grid factories and register them
  schnek::GridFactory<GridType> factory1;
  schnek::GridFactory<GridType> factory2;
  schnek::GridRegistration reg1 = decomposition.registerField(factory1);
  schnek::GridRegistration reg2 = decomposition.registerField(factory2);

  // Get the grid context with multiple registrations
  auto context = decomposition.getGridContext({reg1, reg2});

  // Call forEach with multiple grids
  int callCount = 0;
  context.forEach([&callCount, &localRange](const RangeType &range, GridType &grid1, GridType &grid2) {
    callCount++;
    
    // Verify range
    BOOST_CHECK_EQUAL(range.getLo()[0], localRange.getLo()[0]);
    BOOST_CHECK_EQUAL(range.getLo()[1], localRange.getLo()[1]);
    BOOST_CHECK_EQUAL(range.getHi()[0], localRange.getHi()[0]);
    BOOST_CHECK_EQUAL(range.getHi()[1], localRange.getHi()[1]);
    
    // Verify grid1 dimensions
    BOOST_CHECK_EQUAL(grid1.getLo()[0], localRange.getLo()[0]);
    BOOST_CHECK_EQUAL(grid1.getLo()[1], localRange.getLo()[1]);
    BOOST_CHECK_EQUAL(grid1.getHi()[0], localRange.getHi()[0]);
    BOOST_CHECK_EQUAL(grid1.getHi()[1], localRange.getHi()[1]);
    
    // Verify grid2 dimensions
    BOOST_CHECK_EQUAL(grid2.getLo()[0], localRange.getLo()[0]);
    BOOST_CHECK_EQUAL(grid2.getLo()[1], localRange.getLo()[1]);
    BOOST_CHECK_EQUAL(grid2.getHi()[0], localRange.getHi()[0]);
    BOOST_CHECK_EQUAL(grid2.getHi()[1], localRange.getHi()[1]);
    
    // Verify that the two grids are different objects (different addresses)
    BOOST_CHECK_NE(static_cast<void*>(&grid1), static_cast<void*>(&grid2));
  });

  BOOST_CHECK_EQUAL(callCount, 1);
}

BOOST_AUTO_TEST_CASE( foreach_grid_modification_2d )
{
  using GridType = schnek::Grid<double, 2>;
  using RangeType = schnek::Range<ptrdiff_t, 2>;
  using DomainType = schnek::Range<double, 2>;
  using IndexType = schnek::Array<ptrdiff_t, 2>;
  using DomainLimitType = schnek::Array<double, 2>;

  MockDomainDecomposition<2> decomposition;

  // Set up global range and domain
  RangeType globalRange(IndexType(0, 0), IndexType(10, 10));
  DomainType globalDomain(DomainLimitType(0.0, 0.0), DomainLimitType(1.0, 1.0));
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);

  // Add a local range
  RangeType localRange(IndexType(0, 0), IndexType(5, 5));
  DomainType localDomain(DomainLimitType(0.0, 0.0), DomainLimitType(0.5, 0.5));
  decomposition.testAddLocalRange(localRange, localDomain);

  // Create a grid factory and register it
  schnek::GridFactory<GridType> factory;
  schnek::GridRegistration reg = decomposition.registerField(factory);

  // Get the grid context
  auto context = decomposition.getGridContext({reg});

  // Modify the grid through forEach
  double testValue = 42.0;
  context.forEach([testValue](const RangeType &range, GridType &grid) {
    for (ptrdiff_t i = range.getLo()[0]; i <= range.getHi()[0]; ++i) {
      for (ptrdiff_t j = range.getLo()[1]; j <= range.getHi()[1]; ++j) {
        grid(i, j) = testValue;
      }
    }
  });

  // Verify the modification persisted
  context.forEach([testValue](const RangeType &range, GridType &grid) {
    for (ptrdiff_t i = range.getLo()[0]; i <= range.getHi()[0]; ++i) {
      for (ptrdiff_t j = range.getLo()[1]; j <= range.getHi()[1]; ++j) {
        BOOST_CHECK_EQUAL(grid(i, j), testValue);
      }
    }
  });
}

BOOST_AUTO_TEST_CASE( foreach_register_after_add_range )
{
  using GridType = schnek::Grid<double, 2>;
  using RangeType = schnek::Range<ptrdiff_t, 2>;
  using DomainType = schnek::Range<double, 2>;
  using IndexType = schnek::Array<ptrdiff_t, 2>;
  using DomainLimitType = schnek::Array<double, 2>;

  MockDomainDecomposition<2> decomposition;

  // Set up global range and domain
  RangeType globalRange(IndexType(0, 0), IndexType(100, 100));
  DomainType globalDomain(DomainLimitType(0.0, 0.0), DomainLimitType(10.0, 10.0));
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);

  // Add local ranges BEFORE registering fields
  RangeType localRange1(IndexType(0, 0), IndexType(50, 50));
  DomainType localDomain1(DomainLimitType(0.0, 0.0), DomainLimitType(5.0, 5.0));
  decomposition.testAddLocalRange(localRange1, localDomain1);

  RangeType localRange2(IndexType(51, 51), IndexType(100, 100));
  DomainType localDomain2(DomainLimitType(5.1, 5.1), DomainLimitType(10.0, 10.0));
  decomposition.testAddLocalRange(localRange2, localDomain2);

  // Now register fields
  schnek::GridFactory<GridType> factory;
  schnek::GridRegistration reg = decomposition.registerField(factory);

  // Get the grid context
  auto context = decomposition.getGridContext({reg});

  // Call forEach and verify it iterates over all pre-existing ranges
  int callCount = 0;
  std::vector<RangeType> expectedRanges = {localRange1, localRange2};
  
  context.forEach([&callCount, &expectedRanges](const RangeType &range, GridType & /* grid */) {
    BOOST_REQUIRE_LT(callCount, static_cast<int>(expectedRanges.size()));
    
    const RangeType &expected = expectedRanges[callCount];
    BOOST_CHECK_EQUAL(range.getLo()[0], expected.getLo()[0]);
    BOOST_CHECK_EQUAL(range.getLo()[1], expected.getLo()[1]);
    BOOST_CHECK_EQUAL(range.getHi()[0], expected.getHi()[0]);
    BOOST_CHECK_EQUAL(range.getHi()[1], expected.getHi()[1]);
    
    callCount++;
  });

  BOOST_CHECK_EQUAL(callCount, 2);
}

BOOST_AUTO_TEST_CASE( foreach_add_range_after_register )
{
  using GridType = schnek::Grid<double, 2>;
  using RangeType = schnek::Range<ptrdiff_t, 2>;
  using DomainType = schnek::Range<double, 2>;
  using IndexType = schnek::Array<ptrdiff_t, 2>;
  using DomainLimitType = schnek::Array<double, 2>;

  MockDomainDecomposition<2> decomposition;

  // Set up global range and domain
  RangeType globalRange(IndexType(0, 0), IndexType(100, 100));
  DomainType globalDomain(DomainLimitType(0.0, 0.0), DomainLimitType(10.0, 10.0));
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);

  // Register fields BEFORE adding ranges
  schnek::GridFactory<GridType> factory;
  schnek::GridRegistration reg = decomposition.registerField(factory);

  // Add local ranges AFTER registering fields
  RangeType localRange1(IndexType(0, 0), IndexType(50, 50));
  DomainType localDomain1(DomainLimitType(0.0, 0.0), DomainLimitType(5.0, 5.0));
  decomposition.testAddLocalRange(localRange1, localDomain1);

  RangeType localRange2(IndexType(51, 51), IndexType(100, 100));
  DomainType localDomain2(DomainLimitType(5.1, 5.1), DomainLimitType(10.0, 10.0));
  decomposition.testAddLocalRange(localRange2, localDomain2);

  // Get the grid context
  auto context = decomposition.getGridContext({reg});

  // Call forEach and verify it iterates over all ranges added after registration
  int callCount = 0;
  std::vector<RangeType> expectedRanges = {localRange1, localRange2};
  
  context.forEach([&callCount, &expectedRanges](const RangeType &range, GridType & /* grid */) {
    BOOST_REQUIRE_LT(callCount, static_cast<int>(expectedRanges.size()));
    
    const RangeType &expected = expectedRanges[callCount];
    BOOST_CHECK_EQUAL(range.getLo()[0], expected.getLo()[0]);
    BOOST_CHECK_EQUAL(range.getLo()[1], expected.getLo()[1]);
    BOOST_CHECK_EQUAL(range.getHi()[0], expected.getHi()[0]);
    BOOST_CHECK_EQUAL(range.getHi()[1], expected.getHi()[1]);
    
    callCount++;
  });

  BOOST_CHECK_EQUAL(callCount, 2);
}

BOOST_AUTO_TEST_CASE( foreach_mixed_registration_and_ranges_with_convolution )
{
  using DoubleGridType = schnek::Grid<double, 2>;
  using IntGridType = schnek::Grid<int, 2>;
  using FieldType = schnek::Field<double, 2>;
  using RangeType = schnek::Range<ptrdiff_t, 2>;
  using DomainType = schnek::Range<double, 2>;
  using IndexType = schnek::Array<ptrdiff_t, 2>;
  using DomainLimitType = schnek::Array<double, 2>;
  using StaggerType = schnek::Array<bool, 2>;

  MockDomainDecomposition<2> decomposition;

  // Set up global range and domain
  RangeType globalRange(IndexType(0, 0), IndexType(100, 100));
  DomainType globalDomain(DomainLimitType(0.0, 0.0), DomainLimitType(10.0, 10.0));
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);

  // Step 1: Add first local range
  RangeType localRange1(IndexType(10, 10), IndexType(30, 30));
  DomainType localDomain1(DomainLimitType(1.0, 1.0), DomainLimitType(3.0, 3.0));
  decomposition.testAddLocalRange(localRange1, localDomain1);

  // Step 2: Register Grid<double, 2> - this will create a grid for localRange1
  schnek::GridFactory<DoubleGridType> doubleGridFactory;
  schnek::GridRegistration doubleGridReg = decomposition.registerField(doubleGridFactory);

  // Step 3: Add second local range
  RangeType localRange2(IndexType(40, 40), IndexType(60, 60));
  DomainType localDomain2(DomainLimitType(4.0, 4.0), DomainLimitType(6.0, 6.0));
  decomposition.testAddLocalRange(localRange2, localDomain2);

  // Step 4: Register Grid<int, 2> - this will create grids for localRange1 and localRange2
  schnek::GridFactory<IntGridType> intGridFactory;
  schnek::GridRegistration intGridReg = decomposition.registerField(intGridFactory);

  // Step 5: Register Field<double, 2> with no stagger and 2 ghost cells
  StaggerType noStagger(false);
  int ghostCells = 2;
  schnek::GridFactory<FieldType> fieldFactory(noStagger, ghostCells);
  schnek::GridRegistration fieldReg = decomposition.registerField(fieldFactory);

  // Step 6: Add third local range
  RangeType localRange3(IndexType(70, 70), IndexType(90, 90));
  DomainType localDomain3(DomainLimitType(7.0, 7.0), DomainLimitType(9.0, 9.0));
  decomposition.testAddLocalRange(localRange3, localDomain3);

  // Get the grid context with all three registrations
  auto context = decomposition.getGridContext({doubleGridReg, intGridReg, fieldReg});

  // Initialize the int grid and field with test values before convolution
  context.forEach([](const RangeType &range, DoubleGridType &doubleGrid, IntGridType &intGrid, FieldType &field) {
    // Initialize intGrid with a simple pattern (used as multiplier)
    for (ptrdiff_t i = range.getLo()[0]; i <= range.getHi()[0]; ++i) {
      for (ptrdiff_t j = range.getLo()[1]; j <= range.getHi()[1]; ++j) {
        intGrid(i, j) = 2;  // Multiplier of 2
      }
    }

    // Initialize field with values including ghost cells
    // The field should have ghost cells padding: [lo-2, hi+2] in each dimension
    ptrdiff_t fieldLoI = field.getLo()[0];
    ptrdiff_t fieldHiI = field.getHi()[0];
    ptrdiff_t fieldLoJ = field.getLo()[1];
    ptrdiff_t fieldHiJ = field.getHi()[1];
    
    // Verify the field has the expected ghost cell padding
    BOOST_CHECK_EQUAL(fieldLoI, range.getLo()[0] - 2);
    BOOST_CHECK_EQUAL(fieldHiI, range.getHi()[0] + 2);
    BOOST_CHECK_EQUAL(fieldLoJ, range.getLo()[1] - 2);
    BOOST_CHECK_EQUAL(fieldHiJ, range.getHi()[1] + 2);

    // Fill the entire field (including ghost cells) with a simple pattern
    for (ptrdiff_t i = fieldLoI; i <= fieldHiI; ++i) {
      for (ptrdiff_t j = fieldLoJ; j <= fieldHiJ; ++j) {
        field(i, j) = 1.0;  // Uniform value for simple convolution test
      }
    }

    // Initialize doubleGrid to zero
    for (ptrdiff_t i = range.getLo()[0]; i <= range.getHi()[0]; ++i) {
      for (ptrdiff_t j = range.getLo()[1]; j <= range.getHi()[1]; ++j) {
        doubleGrid(i, j) = 0.0;
      }
    }
  });

  // Now perform the convolution calculation
  // The convolution uses a 5x5 kernel (using 2 ghost cells in each direction)
  context.forEach([](const RangeType &range, DoubleGridType &doubleGrid, IntGridType &intGrid, FieldType &field) {
    // Perform a local convolution of the field using the ghost cells
    // The kernel is a simple averaging over a 5x5 neighborhood (radius 2)
    for (ptrdiff_t i = range.getLo()[0]; i <= range.getHi()[0]; ++i) {
      for (ptrdiff_t j = range.getLo()[1]; j <= range.getHi()[1]; ++j) {
        double sum = 0.0;
        int count = 0;
        
        // Sum over 5x5 neighborhood centered at (i, j)
        for (ptrdiff_t di = -2; di <= 2; ++di) {
          for (ptrdiff_t dj = -2; dj <= 2; ++dj) {
            sum += field(i + di, j + dj);
            ++count;
          }
        }
        
        // Average and multiply by the int grid value
        double convolutionResult = (sum / count) * intGrid(i, j);
        doubleGrid(i, j) = convolutionResult;
      }
    }
  });

  // Verify the results
  // Since field was filled with 1.0 uniformly, the convolution average is 1.0
  // Multiplied by intGrid value of 2, the result should be 2.0
  int rangeCount = 0;
  std::vector<RangeType> expectedRanges = {localRange1, localRange2, localRange3};
  
  context.forEach([&rangeCount, &expectedRanges](const RangeType &range, DoubleGridType &doubleGrid, IntGridType &intGrid, FieldType &field) {
    (void)intGrid;  // Suppress unused warning
    (void)field;    // Suppress unused warning
    
    BOOST_REQUIRE_LT(rangeCount, static_cast<int>(expectedRanges.size()));
    
    // Verify range matches expected
    const RangeType &expected = expectedRanges[rangeCount];
    BOOST_CHECK_EQUAL(range.getLo()[0], expected.getLo()[0]);
    BOOST_CHECK_EQUAL(range.getLo()[1], expected.getLo()[1]);
    BOOST_CHECK_EQUAL(range.getHi()[0], expected.getHi()[0]);
    BOOST_CHECK_EQUAL(range.getHi()[1], expected.getHi()[1]);
    
    // Verify convolution result: average of 1.0 * multiplier of 2 = 2.0
    for (ptrdiff_t i = range.getLo()[0]; i <= range.getHi()[0]; ++i) {
      for (ptrdiff_t j = range.getLo()[1]; j <= range.getHi()[1]; ++j) {
        BOOST_CHECK_CLOSE(doubleGrid(i, j), 2.0, 1e-10);
      }
    }
    
    ++rangeCount;
  });

  BOOST_CHECK_EQUAL(rangeCount, 3);
}

BOOST_AUTO_TEST_CASE(particle_registration_context_access) {
  using RangeType = schnek::Range<ptrdiff_t, 1>;
  using DomainType = schnek::Range<double, 1>;
  using IndexType = schnek::Array<ptrdiff_t, 1>;
  using DomainLimitType = schnek::Array<double, 1>;
  using Container = std::vector<ContextParticle>;

  MockDomainDecomposition<1> decomposition;
  decomposition.testAddLocalRange(
      RangeType(IndexType(0), IndexType(9)), DomainType(DomainLimitType(0.0), DomainLimitType(10.0))
  );
  schnek::ParticleContainerFactory<Container> factory;
  const auto registration = decomposition.registerParticleData(factory, ContextParticleAccessor{});

  auto context = decomposition.getGridContext({registration});
  context.forEach([](const RangeType &, Container &particles) {
    particles.push_back(ContextParticle{{0.5}, 1234});
  });
  context.forEach([](const RangeType &, Container &particles) {
    BOOST_REQUIRE_EQUAL(particles.size(), 1u);
    BOOST_CHECK_EQUAL(particles.front().id, 1234);
  });
}

BOOST_AUTO_TEST_CASE(mixed_grid_particle_registration_order_and_null_skip) {
  using FieldType = schnek::Field<double, 1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;
  using DomainType = schnek::Range<double, 1>;
  using IndexType = schnek::Array<ptrdiff_t, 1>;
  using DomainLimitType = schnek::Array<double, 1>;
  using Container = std::vector<ContextParticle>;

  MockDomainDecomposition<1> decomposition;
  const RangeType local0(IndexType(0), IndexType(4));
  const RangeType local1(IndexType(5), IndexType(9));
  decomposition.testAddLocalRange(local0, DomainType(DomainLimitType(0.0), DomainLimitType(5.0)));
  decomposition.testAddLocalRange(local1, DomainType(DomainLimitType(5.0), DomainLimitType(10.0)));
  typename FieldType::StaggerType noStagger(false);
  schnek::GridFactory<FieldType> gridFactory(noStagger, 0);
  schnek::ParticleContainerFactory<Container> particleFactory;
  const auto gridRegistration = decomposition.registerField(gridFactory, RangeType(IndexType(2), IndexType(7)));
  const auto particleRegistration = decomposition.registerParticleData(particleFactory, ContextParticleAccessor{});

  auto gridFirst = decomposition.getGridContext({gridRegistration, particleRegistration});
  int gridFirstCalls = 0;
  gridFirst.forEach([&](const RangeType &range, FieldType &grid, Container &) {
    const RangeType expected(IndexType(gridFirstCalls == 0 ? 2 : 5), IndexType(gridFirstCalls == 0 ? 4 : 7));
    BOOST_CHECK_EQUAL(range.getLo()[0], expected.getLo()[0]);
    BOOST_CHECK_EQUAL(range.getHi()[0], expected.getHi()[0]);
    BOOST_CHECK_EQUAL(grid.getLo()[0], expected.getLo()[0]);
    BOOST_CHECK_EQUAL(grid.getHi()[0], expected.getHi()[0]);
    ++gridFirstCalls;
  });
  BOOST_CHECK_EQUAL(gridFirstCalls, 2);

  auto particleFirst = decomposition.getGridContext({particleRegistration, gridRegistration});
  int particleFirstCalls = 0;
  particleFirst.forEach([&](const RangeType &range, Container &, FieldType &grid) {
    const RangeType expected = particleFirstCalls == 0 ? local0 : local1;
    BOOST_CHECK_EQUAL(range.getLo()[0], expected.getLo()[0]);
    BOOST_CHECK_EQUAL(range.getHi()[0], expected.getHi()[0]);
    BOOST_CHECK_EQUAL(grid.getLo()[0], particleFirstCalls == 0 ? 2 : 5);
    ++particleFirstCalls;
  });
  BOOST_CHECK_EQUAL(particleFirstCalls, 2);

  const auto nullGridRegistration =
      decomposition.registerField(gridFactory, RangeType(IndexType(1), IndexType(4)));
  auto nullContext = decomposition.getGridContext({nullGridRegistration, particleRegistration});
  int nonNullCalls = 0;
  nullContext.forEach([&](const RangeType &, FieldType &, Container &) { ++nonNullCalls; });
  BOOST_CHECK_EQUAL(nonNullCalls, 1);
}

BOOST_AUTO_TEST_CASE(two_particle_registrations_and_type_validation) {
  using RangeType = schnek::Range<ptrdiff_t, 1>;
  using DomainType = schnek::Range<double, 1>;
  using IndexType = schnek::Array<ptrdiff_t, 1>;
  using DomainLimitType = schnek::Array<double, 1>;
  using ContainerA = std::vector<ContextParticle>;
  using ContainerB = std::vector<ContextOtherParticle>;
  using GridType = schnek::Grid<double, 1>;

  MockDomainDecomposition<1> decomposition;
  decomposition.testAddLocalRange(
      RangeType(IndexType(0), IndexType(9)), DomainType(DomainLimitType(0.0), DomainLimitType(10.0))
  );
  schnek::ParticleContainerFactory<ContainerA> factoryA;
  schnek::ParticleContainerFactory<ContainerB> factoryB;
  const auto registrationA = decomposition.registerParticleData(factoryA, ContextParticleAccessor{});
  const auto registrationB = decomposition.registerParticleData(factoryB, ContextOtherParticleAccessor{});

  auto context = decomposition.getGridContext({registrationA, registrationB});
  context.forEach([](const RangeType &, ContainerA &particlesA, ContainerB &particlesB) {
    particlesA.push_back(ContextParticle{{0.5}, 21});
    particlesB.push_back(ContextOtherParticle{{0.5}, 42});
  });
  context.forEach([](const RangeType &, ContainerA &particlesA, ContainerB &particlesB) {
    BOOST_REQUIRE_EQUAL(particlesA.size(), 1u);
    BOOST_REQUIRE_EQUAL(particlesB.size(), 1u);
    BOOST_CHECK_EQUAL(particlesA.front().id, 21);
    BOOST_CHECK_EQUAL(particlesB.front().id, 42);
  });

  BOOST_CHECK_THROW(context.forEach([](const RangeType &, ContainerB &, ContainerA &) {}), schnek::ScheckException);
  BOOST_CHECK_THROW(context.forEach([](const RangeType &) {}), schnek::ScheckException);

  schnek::GridFactory<GridType> gridFactory;
  const auto gridRegistration = decomposition.registerField(gridFactory);
  auto gridAsParticle = decomposition.getGridContext({gridRegistration});
  BOOST_CHECK_THROW(gridAsParticle.forEach([](const RangeType &, ContainerA &) {}), schnek::ScheckException);

  auto particleAsGrid = decomposition.getGridContext({registrationA});
  BOOST_CHECK_THROW(particleAsGrid.forEach([](const RangeType &, GridType &) {}), schnek::ScheckException);
  BOOST_CHECK_THROW(
      decomposition.getGridContext({schnek::ParticleRegistration{-987654}}), schnek::ScheckException
  );
}

BOOST_AUTO_TEST_CASE(foreach_local_region_single_range_1d)
{
  using GridType = schnek::Grid<double, 1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;
  using DomainType = schnek::Range<double, 1>;
  using IndexType = schnek::Array<ptrdiff_t, 1>;
  using DomainLimitType = schnek::Array<double, 1>;

  MockDomainDecomposition<1> decomposition;
  const RangeType globalRange(IndexType(0), IndexType(9));
  const DomainType globalDomain(DomainLimitType(-1.0), DomainLimitType(1.0));
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.testAddLocalRange(globalRange, globalDomain);

  schnek::GridFactory<GridType> factory;
  const auto registration = decomposition.registerField(factory);
  auto context = decomposition.getGridContext({registration});

  int calls = 0;
  context.forEach([&](const MockDomainDecomposition<1>::LocalRegion &region, GridType &) {
    ++calls;
    BOOST_CHECK_EQUAL(region.index, 0u);
    BOOST_CHECK_EQUAL(region.range.getLo()[0], globalRange.getLo()[0]);
    BOOST_CHECK_EQUAL(region.range.getHi()[0], globalRange.getHi()[0]);
    BOOST_CHECK_EQUAL(region.domain.getLo()[0], globalDomain.getLo()[0]);
    BOOST_CHECK_EQUAL(region.domain.getHi()[0], globalDomain.getHi()[0]);
    BOOST_CHECK(region.isBoundLo(0));
    BOOST_CHECK(region.isBoundHi(0));
  });
  BOOST_CHECK_EQUAL(calls, 1);
}

BOOST_AUTO_TEST_CASE(foreach_local_region_tiled_2d)
{
  using GridType = schnek::Grid<double, 2>;
  using RangeType = schnek::Range<ptrdiff_t, 2>;
  using DomainType = schnek::Range<double, 2>;
  using IndexType = schnek::Array<ptrdiff_t, 2>;
  using DomainLimitType = schnek::Array<double, 2>;
  using LocalRegion = MockDomainDecomposition<2>::LocalRegion;

  MockDomainDecomposition<2> decomposition;
  decomposition.setGlobalRange(RangeType(IndexType(0, 0), IndexType(3, 3)));
  decomposition.setGlobalDomain(DomainType(DomainLimitType(0.0, 0.0), DomainLimitType(2.0, 2.0)));

  const std::vector<RangeType> ranges = {
      RangeType(IndexType(0, 0), IndexType(1, 1)),
      RangeType(IndexType(2, 0), IndexType(3, 1)),
      RangeType(IndexType(0, 2), IndexType(1, 3)),
      RangeType(IndexType(2, 2), IndexType(3, 3))
  };
  const std::vector<DomainType> domains = {
      DomainType(DomainLimitType(0.0, 0.0), DomainLimitType(1.0, 1.0)),
      DomainType(DomainLimitType(1.0, 0.0), DomainLimitType(2.0, 1.0)),
      DomainType(DomainLimitType(0.0, 1.0), DomainLimitType(1.0, 2.0)),
      DomainType(DomainLimitType(1.0, 1.0), DomainLimitType(2.0, 2.0))
  };
  const std::array<std::array<bool, 2>, 4> expectedBoundLo = {{
      {{true, true}}, {{false, true}}, {{true, false}}, {{false, false}}
  }};
  const std::array<std::array<bool, 2>, 4> expectedBoundHi = {{
      {{false, false}}, {{true, false}}, {{false, true}}, {{true, true}}
  }};
  for (std::size_t i = 0; i < ranges.size(); ++i) {
    decomposition.testAddLocalRange(ranges[i], domains[i]);
  }

  schnek::GridFactory<GridType> factory;
  const auto registration = decomposition.registerField(factory);
  auto context = decomposition.getGridContext({registration});

  std::size_t calls = 0;
  context.forEach([&](const LocalRegion &region, GridType &) {
    BOOST_REQUIRE_LT(calls, ranges.size());
    BOOST_CHECK_EQUAL(region.index, calls);
    for (std::size_t d = 0; d < 2; ++d) {
      BOOST_CHECK_EQUAL(region.range.getLo()[d], ranges[calls].getLo()[d]);
      BOOST_CHECK_EQUAL(region.range.getHi()[d], ranges[calls].getHi()[d]);
      BOOST_CHECK_EQUAL(region.domain.getLo()[d], domains[calls].getLo()[d]);
      BOOST_CHECK_EQUAL(region.domain.getHi()[d], domains[calls].getHi()[d]);
      BOOST_CHECK_EQUAL(region.isBoundLo(d), expectedBoundLo[calls][d]);
      BOOST_CHECK_EQUAL(region.isBoundHi(d), expectedBoundHi[calls][d]);
    }
    ++calls;
  });
  BOOST_CHECK_EQUAL(calls, ranges.size());
}

BOOST_AUTO_TEST_CASE(foreach_local_region_ignores_ghosted_grid_range)
{
  using FieldType = schnek::Field<double, 1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;
  using DomainType = schnek::Range<double, 1>;
  using IndexType = schnek::Array<ptrdiff_t, 1>;
  using DomainLimitType = schnek::Array<double, 1>;
  using LocalRegion = MockDomainDecomposition<1>::LocalRegion;

  MockDomainDecomposition<1> decomposition;
  const RangeType localRange(IndexType(0), IndexType(9));
  const DomainType localDomain(DomainLimitType(0.0), DomainLimitType(10.0));
  decomposition.setGlobalRange(localRange);
  decomposition.setGlobalDomain(localDomain);
  decomposition.testAddLocalRange(localRange, localDomain);

  typename FieldType::StaggerType noStagger(false);
  schnek::GridFactory<FieldType> factory(noStagger, 2);
  const auto registration = decomposition.registerField(factory);
  auto context = decomposition.getGridContext({registration});

  int regionCalls = 0;
  context.forEach([&](const LocalRegion &region, FieldType &field) {
    ++regionCalls;
    BOOST_CHECK_EQUAL(region.range.getLo()[0], localRange.getLo()[0]);
    BOOST_CHECK_EQUAL(region.range.getHi()[0], localRange.getHi()[0]);
    BOOST_CHECK(region.isBoundLo(0));
    BOOST_CHECK(region.isBoundHi(0));
    BOOST_CHECK_EQUAL(field.getLo()[0], localRange.getLo()[0] - 2);
    BOOST_CHECK_EQUAL(field.getHi()[0], localRange.getHi()[0] + 2);
  });
  BOOST_CHECK_EQUAL(regionCalls, 1);

  // The legacy RangeType callback uses the field's inner range, while the field storage includes ghosts.
  int rangeCalls = 0;
  context.forEach([&](const RangeType &range, FieldType &field) {
    ++rangeCalls;
    BOOST_CHECK_EQUAL(range.getLo()[0], localRange.getLo()[0]);
    BOOST_CHECK_EQUAL(range.getHi()[0], localRange.getHi()[0]);
    BOOST_CHECK_EQUAL(field.getLo()[0], localRange.getLo()[0] - 2);
    BOOST_CHECK_EQUAL(field.getHi()[0], localRange.getHi()[0] + 2);
    BOOST_CHECK_EQUAL(range.getLo()[0], field.getInnerRange().getLo()[0]);
    BOOST_CHECK_EQUAL(range.getHi()[0], field.getInnerRange().getHi()[0]);
  });
  BOOST_CHECK_EQUAL(rangeCalls, 1);
}

BOOST_AUTO_TEST_CASE(foreach_local_region_index_with_subrange_skip)
{
  using GridType = schnek::Grid<double, 1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;
  using DomainType = schnek::Range<double, 1>;
  using IndexType = schnek::Array<ptrdiff_t, 1>;
  using DomainLimitType = schnek::Array<double, 1>;
  using LocalRegion = MockDomainDecomposition<1>::LocalRegion;

  MockDomainDecomposition<1> decomposition;
  decomposition.setGlobalRange(RangeType(IndexType(0), IndexType(14)));
  decomposition.setGlobalDomain(DomainType(DomainLimitType(0.0), DomainLimitType(15.0)));
  decomposition.testAddLocalRange(
      RangeType(IndexType(0), IndexType(4)), DomainType(DomainLimitType(0.0), DomainLimitType(5.0))
  );
  decomposition.testAddLocalRange(
      RangeType(IndexType(5), IndexType(9)), DomainType(DomainLimitType(5.0), DomainLimitType(10.0))
  );
  decomposition.testAddLocalRange(
      RangeType(IndexType(10), IndexType(14)), DomainType(DomainLimitType(10.0), DomainLimitType(15.0))
  );

  schnek::GridFactory<GridType> factory;
  const auto registration = decomposition.registerField(factory, RangeType(IndexType(6), IndexType(8)));
  auto context = decomposition.getGridContext({registration});

  int calls = 0;
  context.forEach([&](const LocalRegion &region, GridType &) {
    ++calls;
    BOOST_CHECK_EQUAL(region.index, 1u);
    BOOST_CHECK_EQUAL(region.range.getLo()[0], 5);
    BOOST_CHECK_EQUAL(region.range.getHi()[0], 9);
  });
  BOOST_CHECK_EQUAL(calls, 1);
}

BOOST_AUTO_TEST_CASE(local_regions_match_foreach_and_follow_layout_changes)
{
  using GridType = schnek::Grid<double, 1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;
  using DomainType = schnek::Range<double, 1>;
  using IndexType = schnek::Array<ptrdiff_t, 1>;
  using DomainLimitType = schnek::Array<double, 1>;
  using LocalRegion = MockDomainDecomposition<1>::LocalRegion;

  MockDomainDecomposition<1> decomposition;
  decomposition.setGlobalRange(RangeType(IndexType(0), IndexType(9)));
  decomposition.setGlobalDomain(DomainType(DomainLimitType(0.0), DomainLimitType(10.0)));
  decomposition.testAddLocalRange(
      RangeType(IndexType(0), IndexType(4)), DomainType(DomainLimitType(0.0), DomainLimitType(5.0))
  );
  decomposition.testAddLocalRange(
      RangeType(IndexType(5), IndexType(9)), DomainType(DomainLimitType(5.0), DomainLimitType(10.0))
  );

  schnek::GridFactory<GridType> factory;
  const auto registration = decomposition.registerField(factory);
  auto context = decomposition.getGridContext({registration});
  const auto initialRegions = decomposition.getLocalRegions();
  std::vector<LocalRegion> callbackRegions;
  context.forEach([&](const LocalRegion &region, GridType &) { callbackRegions.push_back(region); });

  BOOST_REQUIRE_EQUAL(callbackRegions.size(), initialRegions.size());
  for (std::size_t i = 0; i < initialRegions.size(); ++i) {
    BOOST_CHECK_EQUAL(callbackRegions[i].index, initialRegions[i].index);
    BOOST_CHECK_EQUAL(callbackRegions[i].range.getLo()[0], initialRegions[i].range.getLo()[0]);
    BOOST_CHECK_EQUAL(callbackRegions[i].range.getHi()[0], initialRegions[i].range.getHi()[0]);
    BOOST_CHECK_EQUAL(callbackRegions[i].domain.getLo()[0], initialRegions[i].domain.getLo()[0]);
    BOOST_CHECK_EQUAL(callbackRegions[i].domain.getHi()[0], initialRegions[i].domain.getHi()[0]);
    BOOST_CHECK_EQUAL(callbackRegions[i].isBoundLo(0), initialRegions[i].isBoundLo(0));
    BOOST_CHECK_EQUAL(callbackRegions[i].isBoundHi(0), initialRegions[i].isBoundHi(0));
  }

  decomposition.testClearLocalRanges();
  const RangeType newRange(IndexType(2), IndexType(7));
  const DomainType newDomain(DomainLimitType(2.0), DomainLimitType(8.0));
  decomposition.testAddLocalRange(newRange, newDomain);
  auto freshContext = decomposition.getGridContext({registration});
  const auto freshRegions = decomposition.getLocalRegions();

  BOOST_REQUIRE_EQUAL(freshRegions.size(), 1u);
  BOOST_CHECK_EQUAL(freshRegions[0].index, 0u);
  BOOST_CHECK_EQUAL(freshRegions[0].range.getLo()[0], newRange.getLo()[0]);
  BOOST_CHECK_EQUAL(freshRegions[0].range.getHi()[0], newRange.getHi()[0]);
  BOOST_CHECK_EQUAL(freshRegions[0].domain.getLo()[0], newDomain.getLo()[0]);
  BOOST_CHECK_EQUAL(freshRegions[0].domain.getHi()[0], newDomain.getHi()[0]);

  int freshCalls = 0;
  freshContext.forEach([&](const LocalRegion &region, GridType &) {
    ++freshCalls;
    BOOST_CHECK_EQUAL(region.range.getLo()[0], newRange.getLo()[0]);
    BOOST_CHECK_EQUAL(region.range.getHi()[0], newRange.getHi()[0]);
    BOOST_CHECK_EQUAL(region.domain.getLo()[0], newDomain.getLo()[0]);
    BOOST_CHECK_EQUAL(region.domain.getHi()[0], newDomain.getHi()[0]);
  });
  BOOST_CHECK_EQUAL(freshCalls, 1);
}

BOOST_AUTO_TEST_CASE(mock_neighbours_periodic_tiling_2d)
{
  using RangeType = schnek::Range<ptrdiff_t, 2>;
  using DomainType = schnek::Range<double, 2>;
  using IndexType = schnek::Array<ptrdiff_t, 2>;
  using DomainLimitType = schnek::Array<double, 2>;
  using Decomposition = MockDomainDecomposition<2>;

  Decomposition decomposition;
  decomposition.setGlobalRange(RangeType(IndexType(0, 0), IndexType(3, 3)));
  decomposition.setGlobalDomain(DomainType(DomainLimitType(0.0, 0.0), DomainLimitType(2.0, 2.0)));
  decomposition.testAddLocalRange(
      RangeType(IndexType(0, 0), IndexType(1, 1)), DomainType(DomainLimitType(0.0, 0.0), DomainLimitType(1.0, 1.0))
  );
  decomposition.testAddLocalRange(
      RangeType(IndexType(2, 0), IndexType(3, 1)), DomainType(DomainLimitType(1.0, 0.0), DomainLimitType(2.0, 1.0))
  );
  decomposition.testAddLocalRange(
      RangeType(IndexType(0, 2), IndexType(1, 3)), DomainType(DomainLimitType(0.0, 1.0), DomainLimitType(1.0, 2.0))
  );
  decomposition.testAddLocalRange(
      RangeType(IndexType(2, 2), IndexType(3, 3)), DomainType(DomainLimitType(1.0, 1.0), DomainLimitType(2.0, 2.0))
  );

  const auto regions = decomposition.getLocalRegions();
  struct ExpectedNeighbour {
      std::size_t regionIndex;
      std::size_t dim;
      Decomposition::Side side;
      std::size_t neighbourIndex;
  };
  const std::array<ExpectedNeighbour, 8> expected = {{
      {0, 0, Decomposition::Side::Lo, 1},
      {0, 0, Decomposition::Side::Hi, 1},
      {0, 1, Decomposition::Side::Lo, 2},
      {0, 1, Decomposition::Side::Hi, 2},
      {3, 0, Decomposition::Side::Lo, 2},
      {3, 0, Decomposition::Side::Hi, 2},
      {3, 1, Decomposition::Side::Lo, 1},
      {3, 1, Decomposition::Side::Hi, 1}
  }};

  for (const auto &item : expected) {
    const auto neighbours = decomposition.getNeighbours(regions[item.regionIndex], item.dim, item.side);
    BOOST_REQUIRE_EQUAL(neighbours.size(), 1u);
    BOOST_CHECK_EQUAL(neighbours[0].processRank, 0);
    BOOST_CHECK_EQUAL(neighbours[0].regionIndex, item.neighbourIndex);
  }
}

BOOST_AUTO_TEST_SUITE_END()
