/*
 * test_hdfdiagnostic.cpp
 *
 * Created on: 28 Jan 2026
 * Author: Holger Schmitz
 */

#include "../utility.hpp"

#include <diagnostic/hdfdiagnostic.hpp>
#include <grid/grid.hpp>

#include "../decomposition/mock_domain_decomposition.hpp"

#include <boost/test/unit_test.hpp>

#include <cstdio>
#include <string>

#ifdef SCHNEK_HAVE_HDF5

namespace {

  using schnek::test::MockDomainDecomposition;
  using GridType = schnek::Grid<double, 2>;
  using Idx = GridType::IndexType;
  using RangeType = schnek::Range<ptrdiff_t, 2>;
  using DomainType = schnek::Range<double, 2>;

  template<typename Type>
  class DiagnosticTest
      : public schnek::HDFGridDiagnostic<Type, MockDomainDecomposition<2>, schnek::IntervalDiagnostic> {
    public:
      using Base = schnek::HDFGridDiagnostic<Type, MockDomainDecomposition<2>, schnek::IntervalDiagnostic>;

      DiagnosticTest(MockDomainDecomposition<2> &decompositionIn, schnek::GridRegistration registrationIn)
          : decomposition(&decompositionIn), reg(registrationIn) {}

      using Base::close;
      using Base::init;
      using Base::open;
      using Base::write;

    protected:
      MockDomainDecomposition<2> &getDecomposition() override { return *decomposition; }
      schnek::GridRegistration getRegistration() override { return reg; }

      schnek::pHdfAttributes getAttributes() override {
        auto attributes = std::make_shared<schnek::HdfAttributes>();
        attributes->set("answer", answer);
        return attributes;
      }

    private:
      MockDomainDecomposition<2> *decomposition;
      schnek::GridRegistration reg;
      int answer = 42;
  };

  double expected(ptrdiff_t i, ptrdiff_t j) { return static_cast<double>(i * 10 + j); }

  void setupDecomposition(MockDomainDecomposition<2> &decomposition, const RangeType &globalRange) {
    DomainType domain(schnek::Array<double, 2>(0.0, 0.0), schnek::Array<double, 2>(1.0, 1.0));
    decomposition.setGlobalRange(globalRange);
    decomposition.setGlobalDomain(domain);
  }

  /// Read the dataset `name` back into a grid covering [lo, hi]
  GridType readBack(const std::string &filename, const std::string &name, const Idx &lo, const Idx &hi) {
    GridType result(lo, hi);
    schnek::GridContainer<GridType> container;
    container.grid = result;
    container.global_min = lo;
    container.global_max = hi;
    container.local_min = lo;
    container.local_max = hi;

    schnek::HdfIStream input(filename.c_str());
    input.setBlockName(name);
    input.readGrid(container);
    input.close();
    return container.grid;
  }

  bool hasDataset(const std::string &filename, const std::string &name) {
    hid_t file = H5Fopen(filename.c_str(), H5F_ACC_RDONLY, H5P_DEFAULT);
    bool exists = H5Lexists(file, name.c_str(), H5P_DEFAULT) > 0;
    H5Fclose(file);
    return exists;
  }

}  // namespace

BOOST_AUTO_TEST_SUITE(diagnostic)

BOOST_AUTO_TEST_SUITE(hdf)

BOOST_AUTO_TEST_CASE(diagnostic_single_range)
{
  Idx lo(0, 0);
  Idx hi(2, 3);
  RangeType globalRange(lo, hi);

  MockDomainDecomposition<2> decomposition;
  setupDecomposition(decomposition, globalRange);
  decomposition.testAddLocalRange(globalRange, DomainType(schnek::Array<double, 2>(0.0, 0.0), schnek::Array<double, 2>(1.0, 1.0)));

  schnek::GridFactory<GridType> factory;
  schnek::GridRegistration registration = decomposition.registerField(factory);

  decomposition.getGridContext({registration}).forEach([&](const RangeType &, GridType &grid) {
    for (ptrdiff_t i = lo[0]; i <= hi[0]; ++i)
      for (ptrdiff_t j = lo[1]; j <= hi[1]; ++j) grid(i, j) = expected(i, j);
  });

  DiagnosticTest<GridType> diagnostic(decomposition, registration);
  diagnostic.init();

  const std::string filename = "test_hdf_diag_single.h5";
  diagnostic.open(filename);
  diagnostic.write();
  diagnostic.write();
  diagnostic.close();

  GridType result = readBack(filename, "data", lo, hi);
  for (ptrdiff_t i = lo[0]; i <= hi[0]; ++i)
    for (ptrdiff_t j = lo[1]; j <= hi[1]; ++j) BOOST_CHECK_EQUAL(result(i, j), expected(i, j));

  BOOST_CHECK(hasDataset(filename, "data1"));

  hid_t file = H5Fopen(filename.c_str(), H5F_ACC_RDONLY, H5P_DEFAULT);
  int answer = 0;
  hid_t dataset = H5Dopen2(file, "data", H5P_DEFAULT);
  hid_t attribute = H5Aopen(dataset, "answer", H5P_DEFAULT);
  H5Aread(attribute, H5T_NATIVE_INT, &answer);
  H5Aclose(attribute);
  H5Dclose(dataset);
  H5Fclose(file);
  BOOST_CHECK_EQUAL(answer, 42);

  std::remove(filename.c_str());
}

BOOST_AUTO_TEST_CASE(diagnostic_multiple_local_ranges_one_dataset)
{
  Idx lo(0, 0);
  Idx hi(3, 2);
  RangeType globalRange(lo, hi);
  DomainType domain(schnek::Array<double, 2>(0.0, 0.0), schnek::Array<double, 2>(1.0, 1.0));

  MockDomainDecomposition<2> decomposition;
  setupDecomposition(decomposition, globalRange);
  decomposition.testAddLocalRange(RangeType(Idx(0, 0), Idx(1, 2)), domain);
  decomposition.testAddLocalRange(RangeType(Idx(2, 0), Idx(3, 2)), domain);

  schnek::GridFactory<GridType> factory;
  schnek::GridRegistration registration = decomposition.registerField(factory);

  decomposition.getGridContext({registration}).forEach([&](const RangeType &range, GridType &grid) {
    for (ptrdiff_t i = range.getLo()[0]; i <= range.getHi()[0]; ++i)
      for (ptrdiff_t j = range.getLo()[1]; j <= range.getHi()[1]; ++j) grid(i, j) = expected(i, j);
  });

  DiagnosticTest<GridType> diagnostic(decomposition, registration);
  diagnostic.init();

  const std::string filename = "test_hdf_diag_multi.h5";
  diagnostic.open(filename);
  diagnostic.write();
  diagnostic.close();

  GridType result = readBack(filename, "data", lo, hi);
  for (ptrdiff_t i = lo[0]; i <= hi[0]; ++i)
    for (ptrdiff_t j = lo[1]; j <= hi[1]; ++j) BOOST_CHECK_EQUAL(result(i, j), expected(i, j));

  BOOST_CHECK(!hasDataset(filename, "data1"));

  std::remove(filename.c_str());
}

BOOST_AUTO_TEST_CASE(diagnostic_field_excludes_ghost_cells)
{
  using FieldType = schnek::Field<double, 2>;

  Idx lo(0, 0);
  Idx hi(3, 2);
  RangeType globalRange(lo, hi);
  DomainType domain(schnek::Array<double, 2>(0.0, 0.0), schnek::Array<double, 2>(1.0, 1.0));

  MockDomainDecomposition<2> decomposition;
  setupDecomposition(decomposition, globalRange);
  decomposition.testAddLocalRange(globalRange, domain);

  schnek::GridFactory<FieldType> factory(schnek::Array<bool, 2>(false, false), 1);
  schnek::GridRegistration registration = decomposition.registerField(factory);

  decomposition.getGridContext({registration}).forEach([&](const RangeType &, FieldType &field) {
    field = -1.0;
    for (ptrdiff_t i = lo[0]; i <= hi[0]; ++i)
      for (ptrdiff_t j = lo[1]; j <= hi[1]; ++j) field(i, j) = expected(i, j);
  });

  DiagnosticTest<FieldType> diagnostic(decomposition, registration);
  diagnostic.init();

  const std::string filename = "test_hdf_diag_ghost.h5";
  diagnostic.open(filename);
  diagnostic.write();
  diagnostic.close();

  GridType result = readBack(filename, "data", lo, hi);
  for (ptrdiff_t i = lo[0]; i <= hi[0]; ++i)
    for (ptrdiff_t j = lo[1]; j <= hi[1]; ++j) BOOST_CHECK_EQUAL(result(i, j), expected(i, j));

  std::remove(filename.c_str());
}

BOOST_AUTO_TEST_CASE(diagnostic_sub_range_extent)
{
  Idx lo(0, 0);
  Idx hi(5, 5);
  RangeType globalRange(lo, hi);
  RangeType subRange(Idx(2, 1), Idx(4, 3));
  DomainType domain(schnek::Array<double, 2>(0.0, 0.0), schnek::Array<double, 2>(1.0, 1.0));

  MockDomainDecomposition<2> decomposition;
  setupDecomposition(decomposition, globalRange);
  decomposition.testAddLocalRange(globalRange, domain);

  schnek::GridFactory<GridType> factory;
  schnek::GridRegistration registration = decomposition.registerField(factory, subRange);

  decomposition.getGridContext({registration}).forEach([&](const RangeType &range, GridType &grid) {
    for (ptrdiff_t i = range.getLo()[0]; i <= range.getHi()[0]; ++i)
      for (ptrdiff_t j = range.getLo()[1]; j <= range.getHi()[1]; ++j) grid(i, j) = expected(i, j);
  });

  DiagnosticTest<GridType> diagnostic(decomposition, registration);
  diagnostic.init();

  const std::string filename = "test_hdf_diag_sub.h5";
  diagnostic.open(filename);
  diagnostic.write();
  diagnostic.close();

  GridType result = readBack(filename, "data", subRange.getLo(), subRange.getHi());
  for (ptrdiff_t i = 2; i <= 4; ++i)
    for (ptrdiff_t j = 1; j <= 3; ++j) BOOST_CHECK_EQUAL(result(i, j), expected(i, j));

  std::remove(filename.c_str());
}

BOOST_AUTO_TEST_CASE(diagnostic_write_after_rebalance)
{
  Idx lo(0, 0);
  Idx hi(3, 2);
  RangeType globalRange(lo, hi);
  DomainType domain(schnek::Array<double, 2>(0.0, 0.0), schnek::Array<double, 2>(1.0, 1.0));

  MockDomainDecomposition<2> decomposition;
  setupDecomposition(decomposition, globalRange);
  decomposition.testAddLocalRange(globalRange, domain);

  schnek::GridFactory<GridType> factory;
  schnek::GridRegistration registration = decomposition.registerField(factory);

  auto fill = [&](double offset) {
    decomposition.getGridContext({registration}).forEach([&](const RangeType &range, GridType &grid) {
      for (ptrdiff_t i = range.getLo()[0]; i <= range.getHi()[0]; ++i)
        for (ptrdiff_t j = range.getLo()[1]; j <= range.getHi()[1]; ++j) grid(i, j) = expected(i, j) + offset;
    });
  };

  fill(0.0);

  DiagnosticTest<GridType> diagnostic(decomposition, registration);
  diagnostic.init();

  const std::string filename = "test_hdf_diag_rebalance.h5";
  diagnostic.open(filename);
  diagnostic.write();

  // Simulate a rebalance: the layout changes and existing contexts become stale
  decomposition.testClearLocalRanges();
  decomposition.testAddLocalRange(RangeType(Idx(0, 0), Idx(1, 2)), domain);
  decomposition.testAddLocalRange(RangeType(Idx(2, 0), Idx(3, 2)), domain);
  fill(100.0);

  diagnostic.write();
  diagnostic.close();

  GridType before = readBack(filename, "data", lo, hi);
  GridType after = readBack(filename, "data1", lo, hi);
  for (ptrdiff_t i = lo[0]; i <= hi[0]; ++i) {
    for (ptrdiff_t j = lo[1]; j <= hi[1]; ++j) {
      BOOST_CHECK_EQUAL(before(i, j), expected(i, j));
      BOOST_CHECK_EQUAL(after(i, j), expected(i, j) + 100.0);
    }
  }

  std::remove(filename.c_str());
}

BOOST_AUTO_TEST_CASE(diagnostic_dataset_name_counter)
{
  Idx lo(0, 0);
  Idx hi(1, 1);
  RangeType globalRange(lo, hi);
  DomainType domain(schnek::Array<double, 2>(0.0, 0.0), schnek::Array<double, 2>(1.0, 1.0));

  MockDomainDecomposition<2> decomposition;
  setupDecomposition(decomposition, globalRange);
  decomposition.testAddLocalRange(globalRange, domain);

  schnek::GridFactory<GridType> factory;
  schnek::GridRegistration registration = decomposition.registerField(factory);

  DiagnosticTest<GridType> diagnostic(decomposition, registration);
  diagnostic.init();

  const std::string filename = "test_hdf_diag_counter.h5";
  diagnostic.open(filename);
  for (int step = 0; step < 3; ++step) {
    decomposition.getGridContext({registration}).forEach([&](const RangeType &, GridType &grid) { grid = step; });
    diagnostic.write();
  }
  diagnostic.close();

  const char *names[] = {"data", "data1", "data2"};
  for (int step = 0; step < 3; ++step) {
    BOOST_REQUIRE(hasDataset(filename, names[step]));
    GridType result = readBack(filename, names[step], lo, hi);
    BOOST_CHECK_EQUAL(result(0, 0), static_cast<double>(step));
  }
  BOOST_CHECK(!hasDataset(filename, "data3"));

  std::remove(filename.c_str());
}

BOOST_AUTO_TEST_CASE(write_dataset_multiple_pieces_with_ghosts)
{
  // Two buffers with one ghost layer each, covering x in [0,1] and x in [2,3]
  GridType left(Idx(-1, -1), Idx(2, 3));
  GridType right(Idx(1, -1), Idx(4, 3));
  left = -1.0;
  right = -1.0;
  for (ptrdiff_t j = 0; j <= 2; ++j) {
    for (ptrdiff_t i = 0; i <= 1; ++i) left(i, j) = i * 10 + j;
    for (ptrdiff_t i = 2; i <= 3; ++i) right(i, j) = i * 10 + j;
  }

  auto makePiece = [](GridType &g, Idx lo, Idx hi) {
    schnek::HdfPiece<double, 2> piece;
    piece.data = g.getRawData();
    piece.memLo = g.getLo();
    piece.memHi = g.getHi();
    piece.localMin = lo;
    piece.localMax = hi;
    return piece;
  };

  schnek::HdfDatasetLayout<2> layout;
  layout.globalMin = Idx(0, 0);
  layout.globalMax = Idx(3, 2);

  const std::string filename = "test_hdf_write_dataset.h5";
  {
    schnek::HdfOStream out;
    out.open(filename.c_str());
    out.setBlockName("data");
    out.writeDataset<double, 2>(layout, {makePiece(left, Idx(0, 0), Idx(1, 2)), makePiece(right, Idx(2, 0), Idx(3, 2))});
    out.writeDataset<double, 2>(layout, {});
    out.close();
  }

  GridType result(Idx(0, 0), Idx(3, 2));
  schnek::GridContainer<GridType> container;
  container.grid = result;
  container.global_min = Idx(0, 0);
  container.global_max = Idx(3, 2);
  container.local_min = Idx(0, 0);
  container.local_max = Idx(3, 2);

  schnek::HdfIStream in(filename.c_str());
  in.setBlockName("data");
  in.readGrid(container);
  in.close();

  for (ptrdiff_t i = 0; i <= 3; ++i) {
    for (ptrdiff_t j = 0; j <= 2; ++j) {
      BOOST_CHECK_EQUAL(container.grid(i, j), static_cast<double>(i * 10 + j));
    }
  }

  std::remove(filename.c_str());
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE_END()

#endif  // SCHNEK_HAVE_HDF5
