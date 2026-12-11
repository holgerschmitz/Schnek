#include <boost/test/unit_test.hpp>
#include <cmath>
#include <parser.hpp>
#include <sstream>
#include <tools/fieldtools.hpp>

#include "mock_domain_decomposition.hpp"

#ifdef SCHNEK_HAVE_KOKKOS
#include <grid/gridstorage/kokkos-storage.hpp>
#endif

namespace {

  class EquationBlock : public schnek::Block {
    public:
      schnek::Array<double, 2> coords{0.0};
      schnek::Array<schnek::pParameter, 2> coordinateParameters;
      double value = 0.0;
      double other = 0.0;
      schnek::pParameter valueParameter;
      schnek::pParameter otherParameter;

    protected:
      void initParameters(schnek::BlockParameters &parameters) override {
        coordinateParameters = parameters.addArrayParameter("r", coords, schnek::BlockParameters::readonly);
        valueParameter = parameters.addParameter("value", &value);
        otherParameter = parameters.addParameter("other", &other);
      }
  };

  template<typename FieldType>
  void checkFill(bool selectDependent, bool subrange = false) {
    schnek::VariableStorage variables("fill_field", "app");
    schnek::FunctionRegistry functions;
    schnek::registerCMath(functions);
    schnek::BlockClasses classes;
    classes.registerBlock("app");
    classes("app").setClass<EquationBlock>();
    schnek::Parser parser(variables, functions, classes);
    std::istringstream input("value = sin(rx) + 2*ry; other = rx - ry;");
    auto block = std::dynamic_pointer_cast<EquationBlock>(parser.parse(input));
    BOOST_REQUIRE(block);
    auto dependencies = std::make_shared<schnek::DependencyMap>(variables.getRootBlock());
    schnek::DependencyUpdater updater(dependencies);
    updater.addIndependentArray(block->coordinateParameters);
    updater.addDependent(selectDependent ? block->otherParameter : block->valueParameter);

    using Decomposition = schnek::DomainDecomposition<2>;
    using RangeType = typename Decomposition::RangeType;
    using IndexType = typename RangeType::LimitType;
    schnek::test::MockDomainDecomposition<2> decomposition;
    decomposition.setGlobalRange(RangeType(IndexType(-3, 4), IndexType(2, 8)));
    decomposition.setGlobalDomain(
        schnek::Range<double, 2>(schnek::Array<double, 2>(1.0, 2.0), schnek::Array<double, 2>(4.0, 7.0))
    );
    for (ptrdiff_t local = 0; local < 3; ++local) {
      decomposition.testAddLocalRange(
          RangeType(IndexType(-3 + 2 * local, 4), IndexType(-2 + 2 * local, 8)),
          schnek::Range<double, 2>(
              schnek::Array<double, 2>(1.0 + local, 2.0), schnek::Array<double, 2>(2.0 + local, 7.0)
          )
      );
    }
    schnek::GridFactory<FieldType> factory(schnek::Array<bool, 2>(true, false), 1);
    const auto registration = subrange
                                  ? decomposition.registerField(factory, RangeType(IndexType(-2, 5), IndexType(0, 7)))
                                  : decomposition.registerField(factory);
    auto context = decomposition.getGridContext({registration});
    context.forEach([](const RangeType &, FieldType &field) {
      if constexpr (FieldType::iteration_device_capture) {
#ifdef SCHNEK_HAVE_KOKKOS
        Kokkos::deep_copy(field.getKokkosView(), -99.0);
#endif
      } else {
        field = -99.0;
      }
    });

    if (selectDependent) {
      schnek::fill_field<FieldType>(
          registration, decomposition, block->coords, block->value, updater, block->valueParameter
      );
    } else {
      schnek::fill_field<FieldType>(registration, decomposition, block->coords, block->value, updater);
    }

    int localFields = 0;
    context.forEach([&](const RangeType &, FieldType &field) {
      ++localFields;
      // Check independently against global coordinates, including a staggered axis.
      auto check = [&](const auto &pos, double actual) {
        const auto inner = field.getInnerRange();
        const bool inside = pos[0] >= inner.getLo()[0] && pos[0] <= inner.getHi()[0] && pos[1] >= inner.getLo()[1] &&
                            pos[1] <= inner.getHi()[1];
        const double x = 1.0 + (pos[0] + 3 + 0.5) * 0.5;
        const double y = 2.0 + (pos[1] - 4);
        const double expected = inside ? std::sin(x) + 2 * y : -99.0;
        BOOST_CHECK_CLOSE(actual, expected, 1e-10);
      };
      if constexpr (FieldType::iteration_device_capture) {
#ifdef SCHNEK_HAVE_KOKKOS
        auto host = Kokkos::create_mirror_view_and_copy(Kokkos::HostSpace(), field.getKokkosView());
        schnek::RangeCIterationPolicy<2>::forEach(field.getRange(), [&](const auto &pos) {
          check(pos, host(pos[0] - field.getLo()[0], pos[1] - field.getLo()[1]));
        });
#endif
      } else {
        schnek::RangeCIterationPolicy<2>::forEach(field.getRange(), [&](const auto &pos) { check(pos, field[pos]); });
      }
    });
    BOOST_CHECK_EQUAL(localFields, subrange ? 2 : 3);
    if (selectDependent) {
      BOOST_CHECK_EQUAL(block->other, 0.0);
    }
  }

#ifdef SCHNEK_HAVE_KOKKOS
  template<typename T, size_t rank>
  using KokkosHostStorage = schnek::KokkosGridStorage<T, rank, Kokkos::LayoutLeft, Kokkos::HostSpace>;

  template<typename T, size_t rank>
  using KokkosDeviceStorage =
      schnek::KokkosGridStorage<T, rank, Kokkos::LayoutRight, typename Kokkos::DefaultExecutionSpace::memory_space>;
#endif

}  // namespace

BOOST_AUTO_TEST_SUITE(domain_decomposition)
BOOST_AUTO_TEST_SUITE(fill_field)

BOOST_AUTO_TEST_CASE(host_equation) {
  checkFill<schnek::Field<double, 2>>(false);
}

BOOST_AUTO_TEST_CASE(host_selects_dependent_and_subrange) {
  checkFill<schnek::Field<double, 2>>(true, true);
}

#ifdef SCHNEK_HAVE_KOKKOS
BOOST_AUTO_TEST_CASE(kokkos_host_equation) {
  checkFill<schnek::Field<double, 2, KokkosHostStorage>>(false);
}

BOOST_AUTO_TEST_CASE(kokkos_device_selects_dependent_and_subrange) {
  checkFill<schnek::Field<double, 2, KokkosDeviceStorage>>(true, true);
}
#endif

BOOST_AUTO_TEST_SUITE_END()
BOOST_AUTO_TEST_SUITE_END()
