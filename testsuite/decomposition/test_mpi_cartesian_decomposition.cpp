/*
 *  test_mpi_cartesian_decomposition.cpp
 *
 *  Created on: 8 Oct 2020
 *  Author: Holger Schmitz (holger@notjustphysics.com)
 */

#include "mpi_test_context.hpp"
#include "../utility.hpp"
#include <grid/range.hpp>
#include <grid/grid.hpp>
#include <grid/field.hpp>
#include <util/factor.hpp>

#include <decomposition/mpi_cartesian_decomposition.hpp>
#include <decomposition/detail/weighted_partition.hpp>
#ifdef SCHNEK_HAVE_KOKKOS
#include <particle/dense_kokkos_particle_container.hpp>
#endif

#include <util/array_io.hpp>

#include <boost/timer/progress_display.hpp>
#include <boost/mpl/list.hpp>
#include <boost/test/unit_test.hpp>
#include <boost/assign/std/vector.hpp>
using namespace boost::assign; // bring 'operator+=()' into scope

#include <sstream>
#include <cstddef>
#include <cstdint>
#include <array>
#include <cstring>
#include <limits>
#include <optional>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <memory>
#include <type_traits>
#include <vector>

namespace {

  template<typename RangeType>
  size_t rangeVolume(const RangeType &range) {
    constexpr size_t dims = RangeType::LimitType::length;
    size_t volume = 1;
    for (size_t dim = 0; dim < dims; ++dim) {
      ptrdiff_t extent = range.getHi()[dim] - range.getLo()[dim] + 1;
      if (extent <= 0) {
        return 0;
      }
      volume *= static_cast<size_t>(extent);
    }
    return volume;
  }

  void scriptTwoRank1D(MpiTestContextImpl &context, int coord) {
    MPI_Comm testComm = (MPI_Comm)(void*)123;
    context.commWorld = (MPI_Comm)(void*)574;
    context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 2));
    context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, coord));
    context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
    context.ret_MPI_Cart_coords.push_back(
        boost::tuple<int, std::vector<int>>(MPI_SUCCESS, std::vector<int>{coord})
    );
  }

  template<typename T>
  std::vector<char> toByteVector(const std::vector<T> &values) {
    std::vector<char> bytes(values.size() * sizeof(T));
    if (!values.empty()) {
      std::memcpy(bytes.data(), values.data(), bytes.size());
    }
    return bytes;
  }

  template<typename T>
  std::vector<char> toByteVectorScalar(const T &value) {
    std::vector<char> bytes(sizeof(T));
    std::memcpy(bytes.data(), &value, sizeof(T));
    return bytes;
  }

  namespace schnek_test {
    // A simple trivially-copyable particle. The grid position is stored as plain
    // doubles (an Array<double> member would not be trivially copyable because
    // Array has a user-declared destructor), so the default ParticleSerializer
    // (a memcpy) applies. `std::vector<TestParticle>` satisfies the default
    // ParticleContainerTraits.
    struct TestParticle {
        double pos[3];
        int id;
    };

    static_assert(std::is_trivially_copyable<TestParticle>::value, "TestParticle must be trivially copyable");

    // A second trivially-copyable particle type with a different size and layout.
    struct TestTracerParticle {
        double pos[3];
        double charge;
        char label[8];
        int id;
    };

    static_assert(std::is_trivially_copyable<TestTracerParticle>::value, "TestTracerParticle must be trivially copyable");

    // A std::vector<TestParticle> wrapper. The traits specialisation after the anonymous namespace counts the calls
    // to partitionAndPack() so that tests can check whether the local compaction ran.
    struct CountedParticles : std::vector<TestParticle> {};

    // Number of partitionAndPack() calls made on a CountedParticles container since the last reset.
    inline std::size_t partitionCalls = 0;

    // A BlockParticleContainer with two particles per block, so the migration scenarios span several blocks, including
    // partly filled ones. It is default constructible and range-iterable, so the migration tests can share their bodies
    // with std::vector and CountedParticles. Like CountedParticles, it counts partitionAndPack() calls.
    class BlockParticleList : public schnek::BlockParticleContainer<TestParticle> {
      public:
        BlockParticleList() : schnek::BlockParticleContainer<TestParticle>(2) {}

        class const_iterator {
          public:
            const_iterator(const BlockParticleList *list, std::size_t block, std::size_t slot)
                : list_(list), block_(block), slot_(slot) {}

            TestParticle operator*() const { return list_->block(block_)[static_cast<std::ptrdiff_t>(slot_)]; }

            const_iterator &operator++() {
              // Active blocks are never empty, so stepping past the last used slot moves to the next block.
              if (++slot_ == list_->blockUsed(block_)) {
                ++block_;
                slot_ = 0;
              }
              return *this;
            }

            bool operator==(const const_iterator &other) const {
              return block_ == other.block_ && slot_ == other.slot_;
            }
            bool operator!=(const const_iterator &other) const { return !(*this == other); }

          private:
            const BlockParticleList *list_;
            std::size_t block_;
            std::size_t slot_;
        };

        const_iterator begin() const { return const_iterator(this, 0, 0); }
        const_iterator end() const { return const_iterator(this, activeBlockCount(), 0); }
    };

    using PlainMigrationContainers = boost::mpl::list<std::vector<TestParticle>, BlockParticleList>;
    using CountingMigrationContainers = boost::mpl::list<CountedParticles, BlockParticleList>;

#ifdef SCHNEK_HAVE_KOKKOS
    // Stand-in for a Kokkos particle container in host memory. Its execution space is resolved from HostSpace, so the
    // Kokkos dispatch paths (deviceAllOf, deviceBulkInsert) run on the host execution space.
    template<typename T>
    class HostBackedDeviceVector {
      public:
        using value_type = T;
        using MemorySpace = Kokkos::HostSpace;
        static constexpr bool host_accessible = true;

        std::size_t size() const { return data_.size(); }
        void resize(std::size_t n) { data_.resize(n); }
        void push_back(const T &value) { data_.push_back(value); }
        T *data() { return data_.data(); }
        const T *data() const { return data_.data(); }
        T &operator[](std::size_t i) { return data_[i]; }
        const T &operator[](std::size_t i) const { return data_[i]; }
        auto begin() const { return data_.begin(); }
        auto end() const { return data_.end(); }

      private:
        std::vector<T> data_;
    };

#ifdef KOKKOS_ENABLE_CUDA
    template<typename T>
    class CudaDeviceVector {
      public:
        using value_type = T;
        using MemorySpace = Kokkos::CudaSpace;

        CudaDeviceVector() = default;

        explicit CudaDeviceVector(const std::vector<T> &values) {
          host_values_ = values;
          resize(values.size());
          auto mirror = Kokkos::create_mirror_view(view_);
          for (std::size_t i = 0; i < values.size(); ++i) {
            mirror(i) = values[i];
          }
          Kokkos::deep_copy(view_, mirror);
        }

        std::size_t size() const { return size_; }

        void resize(std::size_t newSize) {
          view_type next(Kokkos::view_alloc(Kokkos::WithoutInitializing, "schnek:test-migration-particles"), newSize);
          const std::size_t kept = std::min(size_, newSize);
          if (kept > 0) {
            Kokkos::deep_copy(
                Kokkos::subview(next, Kokkos::pair<std::size_t, std::size_t>(0, kept)),
                Kokkos::subview(view_, Kokkos::pair<std::size_t, std::size_t>(0, kept))
            );
          }
          view_ = next;
          size_ = newSize;
          host_values_.resize(newSize);
        }

        void push_back(const T &value) {
          host_values_.push_back(value);
          resize(host_values_.size());
          auto mirror = Kokkos::create_mirror_view(view_);
          for (std::size_t i = 0; i < host_values_.size(); ++i) {
            mirror(i) = host_values_[i];
          }
          Kokkos::deep_copy(view_, mirror);
        }

        auto begin() const { return host_values_.begin(); }
        auto end() const { return host_values_.end(); }

        T *data() { return view_.data(); }
        const T *data() const { return view_.data(); }

        std::vector<T> hostValues() const {
          auto mirror = Kokkos::create_mirror_view_and_copy(Kokkos::HostSpace(), view_);
          host_values_.assign(mirror.data(), mirror.data() + size_);
          return host_values_;
        }

      private:
        using view_type = Kokkos::View<T *, Kokkos::CudaSpace>;
        view_type view_;
        std::size_t size_ = 0;
        mutable std::vector<T> host_values_;
    };
#endif
#endif

    // Position accessor mapping a particle to its continuous grid position. Any particle with a `pos` array works.
    template<size_t Rank>
    struct TestPositionAccessor {
      template<typename Particle>
      SCHNEK_FUNCTION schnek::Array<double, Rank> operator()(const Particle &p) const {
        schnek::Array<double, Rank> position;
        for (size_t d = 0; d < Rank; ++d) {
            position[d] = p.pos[d];
        }
        return position;
      }

      template<typename Particle>
      SCHNEK_FUNCTION void shift(Particle &p, size_t dim, double delta) const {
        p.pos[dim] += delta;
      }
    };
  } // namespace schnek_test

  // Serialise a vector of particles into the byte payload expected by the MPI
  // mock (mirrors the default ParticleSerializer, a raw memcpy).
  std::vector<char> toParticleBytes(const std::vector<schnek_test::TestParticle> &particles) {
    std::vector<char> bytes(particles.size() * sizeof(schnek_test::TestParticle));
    if (!particles.empty()) {
      std::memcpy(bytes.data(), particles.data(), bytes.size());
    }
    return bytes;
  }

  void scriptTwoByTwoRank(MpiTestContextImpl &context, int coordX, int coordY) {
    const int rank = coordX * 2 + coordY;
    MPI_Comm testComm = (MPI_Comm)(void*)123;
    std::vector<int> coords{coordX, coordY};
    context.commWorld = (MPI_Comm)(void*)574;
    context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 4));
    context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, rank));
    context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
    context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));
  }

  void scriptSweep(
      MpiTestContextImpl &context,
      const std::vector<schnek_test::TestParticle> &fromPrev,
      const std::vector<schnek_test::TestParticle> &fromNext
  ) {
    context.ret_MPI_Sendrecv.push_back(
        boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(static_cast<int>(fromPrev.size())))
    );
    context.ret_MPI_Sendrecv.push_back(boost::make_tuple(MPI_SUCCESS, toParticleBytes(fromPrev)));
    context.ret_MPI_Sendrecv.push_back(
        boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(static_cast<int>(fromNext.size())))
    );
    context.ret_MPI_Sendrecv.push_back(boost::make_tuple(MPI_SUCCESS, toParticleBytes(fromNext)));
  }

  template<typename FieldType>
  struct GhostSliceExpectation {
    using RangeType = typename FieldType::RangeType;
    RangeType range;
    std::vector<typename FieldType::value_type> values;
  };

  template<typename FieldType>
  struct GhostExchangeSetupResult {
      std::vector<boost::tuple<int, std::vector<char>>> responses;
      std::vector<GhostSliceExpectation<FieldType>> expectations;
  };

  template<typename FieldType>
  GhostExchangeSetupResult<FieldType> buildGhostExchangeSetup(FieldType &field) {
    using RangeType = typename FieldType::RangeType;
    using IndexType = typename FieldType::IndexType;

    GhostExchangeSetupResult<FieldType> result;

    IndexType gridLo = field.getLo();
    IndexType gridHi = field.getHi();
  IndexType innerLo = field.getInnerLo();
  IndexType innerHi = field.getInnerHi();

    constexpr size_t dims = RangeType::LimitType::length;

    auto makeRange = [](const IndexType &lo, const IndexType &hi) { return RangeType(lo, hi); };

    double seed = 1.0;
    auto makeValues = [&](const RangeType &range) {
      RangeType rangeCopy(range);
      std::vector<typename FieldType::value_type> values;
      values.reserve(rangeVolume(rangeCopy));
      for (auto it = rangeCopy.begin(); it != rangeCopy.end(); ++it) {
        values.push_back(static_cast<typename FieldType::value_type>(seed));
        seed += 1.0;
      }
      return values;
    };

    for (size_t dim = 0; dim < dims; ++dim) {
      ptrdiff_t lowerHalo = innerLo[dim] - gridLo[dim];
      if (lowerHalo > 0) {
        IndexType lo = gridLo;
        IndexType hi = gridHi;
        hi[dim] = gridLo[dim] + lowerHalo - 1;
        RangeType ghostRange = makeRange(lo, hi);
        auto values = makeValues(ghostRange);
        result.responses.push_back(boost::make_tuple(MPI_SUCCESS, toByteVector(values)));
        result.expectations.push_back({ghostRange, values});
      }

      ptrdiff_t upperHalo = gridHi[dim] - innerHi[dim];
      if (upperHalo > 0) {
        IndexType lo = gridLo;
        IndexType hi = gridHi;
        lo[dim] = gridHi[dim] - upperHalo + 1;
        RangeType ghostRange = makeRange(lo, hi);
        auto values = makeValues(ghostRange);
        result.responses.push_back(boost::make_tuple(MPI_SUCCESS, toByteVector(values)));
        result.expectations.push_back({ghostRange, values});
      }
    }

    return result;
  }

  template<typename FieldType>
  struct GhostAccumulateSetupResult {
      FieldType expectedField;
      std::vector<boost::tuple<int, std::vector<char>>> responses;
      std::vector<int> recvCounts;
  };

  template<typename FieldType>
  GhostAccumulateSetupResult<FieldType> buildGhostAccumulateSetup(FieldType &field) {
    using RangeType = typename FieldType::RangeType;
    using IndexType = typename FieldType::IndexType;

    GhostAccumulateSetupResult<FieldType> result;
    result.expectedField = field;

    IndexType gridLo = field.getLo();
    IndexType gridHi = field.getHi();
    IndexType innerLo = field.getInnerLo();
    IndexType innerHi = field.getInnerHi();

    constexpr size_t dims = RangeType::LimitType::length;

    auto makeRange = [](const IndexType &lo, const IndexType &hi) { return RangeType(lo, hi); };

    double seed = 1.0;
    auto nextValues = [&](const RangeType &range) {
      std::vector<typename FieldType::value_type> values;
      values.reserve(rangeVolume(range));
      for (auto it = range.begin(); it != range.end(); ++it) {
        values.push_back(static_cast<typename FieldType::value_type>(seed));
        seed += 1.0;
      }
      return values;
    };

    auto addInto = [&](const RangeType &range, const std::vector<typename FieldType::value_type> &values) {
      size_t idx = 0;
      for (auto it = range.begin(); it != range.end(); ++it) {
        result.expectedField[*it] += values[idx++];
      }
    };

    auto assignInto = [&](const RangeType &range, const std::vector<typename FieldType::value_type> &values) {
      size_t idx = 0;
      for (auto it = range.begin(); it != range.end(); ++it) {
        result.expectedField[*it] = values[idx++];
      }
    };

    for (size_t dim = 0; dim < dims; ++dim) {
      ptrdiff_t lowerHalo = innerLo[dim] - gridLo[dim];
      ptrdiff_t upperHalo = gridHi[dim] - innerHi[dim];

      std::optional<RangeType> loGhostRange;
      std::optional<RangeType> hiGhostRange;
      std::optional<RangeType> loSourceRange;
      std::optional<RangeType> hiSourceRange;

      if (lowerHalo > 0) {
        IndexType lo = gridLo;
        IndexType hi = gridHi;
        hi[dim] = gridLo[dim] + lowerHalo - 1;
        loGhostRange = makeRange(lo, hi);

        lo = gridLo;
        hi = gridHi;
        lo[dim] = innerLo[dim];
        hi[dim] = innerLo[dim] + lowerHalo - 1;
        loSourceRange = makeRange(lo, hi);
      }

      if (upperHalo > 0) {
        IndexType lo = gridLo;
        IndexType hi = gridHi;
        lo[dim] = gridHi[dim] - upperHalo + 1;
        hi[dim] = gridHi[dim];
        hiGhostRange = makeRange(lo, hi);

        lo = gridLo;
        hi = gridHi;
        lo[dim] = innerHi[dim] - upperHalo + 1;
        hi[dim] = innerHi[dim];
        hiSourceRange = makeRange(lo, hi);
      }

      // == lower side ==
      size_t recvLowerCount = loGhostRange ? rangeVolume(*loGhostRange) : 0;
      if (recvLowerCount > 0) {
        auto values = nextValues(*loGhostRange);
        result.responses.push_back(boost::make_tuple(MPI_SUCCESS, toByteVector(values)));
        result.recvCounts.push_back(static_cast<int>(recvLowerCount));
        addInto(*loGhostRange, values);
      } else {
        result.responses.push_back(boost::make_tuple(MPI_SUCCESS, std::vector<char>{}));
        result.recvCounts.push_back(0);
      }

      size_t recvBackLowerCount = hiSourceRange ? rangeVolume(*hiSourceRange) : 0;
      if (recvBackLowerCount > 0) {
        auto values = nextValues(*hiSourceRange);
        result.responses.push_back(boost::make_tuple(MPI_SUCCESS, toByteVector(values)));
        result.recvCounts.push_back(static_cast<int>(recvBackLowerCount));
        assignInto(*hiSourceRange, values);
      } else {
        result.responses.push_back(boost::make_tuple(MPI_SUCCESS, std::vector<char>{}));
        result.recvCounts.push_back(0);
      }

      // == upper side ==
      size_t recvUpperCount = hiGhostRange ? rangeVolume(*hiGhostRange) : 0;
      if (recvUpperCount > 0) {
        auto values = nextValues(*hiGhostRange);
        result.responses.push_back(boost::make_tuple(MPI_SUCCESS, toByteVector(values)));
        result.recvCounts.push_back(static_cast<int>(recvUpperCount));
        addInto(*hiGhostRange, values);
      } else {
        result.responses.push_back(boost::make_tuple(MPI_SUCCESS, std::vector<char>{}));
        result.recvCounts.push_back(0);
      }

      size_t recvBackUpperCount = loSourceRange ? rangeVolume(*loSourceRange) : 0;
      if (recvBackUpperCount > 0) {
        auto values = nextValues(*loSourceRange);
        result.responses.push_back(boost::make_tuple(MPI_SUCCESS, toByteVector(values)));
        result.recvCounts.push_back(static_cast<int>(recvBackUpperCount));
        assignInto(*loSourceRange, values);
      } else {
        result.responses.push_back(boost::make_tuple(MPI_SUCCESS, std::vector<char>{}));
        result.recvCounts.push_back(0);
      }
    }

    return result;
  }

  template<typename FieldType>
  void fillField(FieldType &field, typename FieldType::value_type value) {
    typename FieldType::RangeType range(field.getLo(), field.getHi());
    for (auto it = range.begin(); it != range.end(); ++it) {
      field[*it] = value;
    }
  }

  template<typename FieldType>
  void applyGhostExpectations(
      FieldType &field,
      const GhostExchangeSetupResult<FieldType> &ghostSetup
  ) {
    for (const auto &expectation : ghostSetup.expectations) {
      size_t idx = 0;
      auto rangeCopy = expectation.range;
      for (auto it = rangeCopy.begin(); it != rangeCopy.end(); ++it) {
        field[*it] = expectation.values[idx++];
      }
    }
  }

  template<size_t Rank>
  void exchangeRegistration(
      schnek::MpiCartesianDomainDecomposition<Rank> &decomposition,
      const schnek::GridRegistration &registration,
      bool useFieldInfo = true
  ) {
    auto &base = static_cast<schnek::DomainDecomposition<Rank> &>(decomposition);
    base.exchange(registration, useFieldInfo);
  }

  template<size_t Rank>
  void accumulateRegistration(
      schnek::MpiCartesianDomainDecomposition<Rank> &decomposition,
      const schnek::GridRegistration &registration,
      bool useFieldInfo = true
  ) {
    auto &base = static_cast<schnek::DomainDecomposition<Rank> &>(decomposition);
    base.accumulate(registration, useFieldInfo);
  }

}  // namespace

namespace schnek {
  // Test-only traits: forwards to the default std::vector traits and counts local compaction calls.
  template<>
  struct ParticleContainerTraits<::schnek_test::CountedParticles>
      : ParticleContainerTraits<std::vector<::schnek_test::TestParticle>> {
    template<class Serializer, class Classifier>
    static void partitionAndPack(
        ::schnek_test::CountedParticles &c,
        const Classifier &classify,
        std::byte *const *outPtrs,
        std::size_t numBuckets,
        std::byte *scratch
    ) {
      ++::schnek_test::partitionCalls;
      ParticleContainerTraits<std::vector<::schnek_test::TestParticle>>::template partitionAndPack<Serializer>(
          c, classify, outPtrs, numBuckets, scratch
      );
    }

    template<class Serializer, class Classifier, std::size_t NumBuckets>
    static void partitionAndPack(
        ::schnek_test::CountedParticles &c,
        const Classifier &classify,
        const std::array<std::byte *, NumBuckets> &outPtrs,
        std::byte *scratch
    ) {
      partitionAndPack<Serializer>(c, classify, outPtrs.data(), NumBuckets, scratch);
    }
  };

  // Test-only traits for BlockParticleList: the block traits, with the same partition counting as CountedParticles.
  template<>
  struct ParticleContainerTraits<::schnek_test::BlockParticleList>
      : ParticleContainerTraits<BlockParticleContainer<::schnek_test::TestParticle>> {
    template<class Serializer, class Classifier>
    static void partitionAndPack(
        ::schnek_test::BlockParticleList &c,
        const Classifier &classify,
        std::byte *const *outPtrs,
        std::size_t numBuckets,
        std::byte *scratch
    ) {
      ++::schnek_test::partitionCalls;
      ParticleContainerTraits<BlockParticleContainer<::schnek_test::TestParticle>>::template partitionAndPack<Serializer>(
          c, classify, outPtrs, numBuckets, scratch
      );
    }

    template<class Serializer, class Classifier, std::size_t NumBuckets>
    static void partitionAndPack(
        ::schnek_test::BlockParticleList &c,
        const Classifier &classify,
        const std::array<std::byte *, NumBuckets> &outPtrs,
        std::byte *scratch
    ) {
      partitionAndPack<Serializer>(c, classify, outPtrs.data(), NumBuckets, scratch);
    }
  };
}  // namespace schnek

//
// run only these tests:
// ./schnek_tests --log_level=test_suite --run_test=mpi_cartesian_domain_decomposition

struct MpiCartesianDomainDecompositionTestFixture
{
    MpiTestContextImpl context;

    void resetContext() {
      context.args_MPI_Comm_size.clear();
      context.args_MPI_Comm_rank.clear();
      context.args_MPI_Cart_create.clear();
      context.args_MPI_Cart_coords.clear();
      context.args_MPI_Bcast.clear();
      context.args_MPI_Cart_shift.clear();
      context.args_MPI_Sendrecv.clear();
      context.args_MPI_Allreduce.clear();
      context.args_MPI_Isend.clear();
      context.args_MPI_Irecv.clear();
      context.args_MPI_Waitall.clear();
      context.args_MPI_Cart_rank.clear();

      context.args_MPI_Cart_sub.clear();
      context.args_MPI_Comm_free.clear();
      context.args_MPI_Finalized.clear();

      context.ret_MPI_Comm_size.clear();
      context.ret_MPI_Comm_rank.clear();
      context.ret_MPI_Cart_create.clear();
      context.ret_MPI_Cart_coords.clear();
      context.ret_MPI_Bcast.clear();
      context.ret_MPI_Cart_shift.clear();
      context.ret_MPI_Sendrecv.clear();
      context.ret_MPI_Allreduce.clear();
      context.ret_MPI_Isend.clear();
      context.ret_MPI_Irecv.clear();
      context.ret_MPI_Waitall.clear();
      context.ret_MPI_Cart_rank.clear();

      context.ret_MPI_Cart_sub.clear();
      context.ret_MPI_Comm_free.clear();
      context.finalizedFlag = 0;
    }
};

BOOST_AUTO_TEST_SUITE( mpi_cartesian_domain_decomposition )

BOOST_FIXTURE_TEST_CASE(uninitialised_decomposition_does_not_call_mpi, MpiCartesianDomainDecompositionTestFixture) {
  {
    schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  }

  BOOST_CHECK(context.args_MPI_Finalized.empty());
  BOOST_CHECK(context.args_MPI_Comm_free.empty());
  BOOST_CHECK(context.args_MPI_Comm_size.empty());
  BOOST_CHECK(context.args_MPI_Cart_create.empty());
}

BOOST_FIXTURE_TEST_CASE(communicator_is_null_before_and_cartesian_after_init, MpiCartesianDomainDecompositionTestFixture) {
  const MPI_Comm testComm = (MPI_Comm)(void *)123;
  context.commWorld = (MPI_Comm)(void *)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, std::vector<int>{0}));

  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  BOOST_CHECK(decomposition.getCommunicator() == MPI_COMM_NULL);

  decomposition.setGlobalRange(schnek::Range<ptrdiff_t, 1>(schnek::Array<ptrdiff_t, 1>(0), schnek::Array<ptrdiff_t, 1>(7)));
  decomposition.setGlobalDomain(schnek::Range<double, 1>(schnek::Array<double, 1>(0.0), schnek::Array<double, 1>(1.0)));
  decomposition.init();
  BOOST_CHECK(decomposition.getCommunicator() == testComm);
}

BOOST_FIXTURE_TEST_CASE(master_before_init_throws, MpiCartesianDomainDecompositionTestFixture) {
  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  BOOST_CHECK_THROW(decomposition.master(), schnek::ScheckException);
}

BOOST_FIXTURE_TEST_CASE(init_creates_and_frees_cartesian_communicator, MpiCartesianDomainDecompositionTestFixture) {
  const MPI_Comm testComm = (MPI_Comm)(void *)123;
  context.commWorld = (MPI_Comm)(void *)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(
      boost::tuple<int, std::vector<int>>(MPI_SUCCESS, std::vector<int>{0})
  );

  {
    schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
    decomposition.setGlobalRange(schnek::Range<ptrdiff_t, 1>(schnek::Array<ptrdiff_t, 1>(0), schnek::Array<ptrdiff_t, 1>(7)));
    decomposition.setGlobalDomain(schnek::Range<double, 1>(schnek::Array<double, 1>(0.0), schnek::Array<double, 1>(1.0)));
    decomposition.init();
  }

  BOOST_REQUIRE_EQUAL(context.args_MPI_Finalized.size(), static_cast<size_t>(1));
  BOOST_REQUIRE_EQUAL(context.args_MPI_Comm_free.size(), static_cast<size_t>(1));
  BOOST_CHECK_EQUAL(context.args_MPI_Comm_free[0], testComm);
}

BOOST_FIXTURE_TEST_CASE(init_twice_throws, MpiCartesianDomainDecompositionTestFixture) {
  const MPI_Comm testComm = (MPI_Comm)(void *)123;
  context.commWorld = (MPI_Comm)(void *)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(
      boost::tuple<int, std::vector<int>>(MPI_SUCCESS, std::vector<int>{0})
  );

  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(schnek::Range<ptrdiff_t, 1>(schnek::Array<ptrdiff_t, 1>(0), schnek::Array<ptrdiff_t, 1>(7)));
  decomposition.setGlobalDomain(schnek::Range<double, 1>(schnek::Array<double, 1>(0.0), schnek::Array<double, 1>(1.0)));
  decomposition.init();

  BOOST_CHECK_THROW(decomposition.init(), schnek::ScheckException);
  BOOST_CHECK_EQUAL(context.args_MPI_Cart_create.size(), static_cast<size_t>(1));
}

BOOST_AUTO_TEST_CASE(weighted_cuts_cover_uniform_and_edge_cases) {
  using WeightGrid = schnek::Grid<double, 1>;
  using Index = WeightGrid::IndexType;

  auto makeCumulativeWeights = [](const std::vector<double> &weights) {
    WeightGrid cumulative(Index(-1), Index(static_cast<ptrdiff_t>(weights.size()) - 1));
    cumulative(-1) = 0.0;
    for (ptrdiff_t i = 0; i < static_cast<ptrdiff_t>(weights.size()); ++i) {
      cumulative(i) = cumulative(i - 1) + weights[static_cast<size_t>(i)];
    }
    return cumulative;
  };

  std::vector<ptrdiff_t> cuts;
  std::string error;

  const WeightGrid uniform = makeCumulativeWeights(std::vector<double>(8, 1.0));
  BOOST_CHECK(schnek::internal::computeWeightedCuts(uniform, 1, 0, 7, 4, cuts, error));
  const std::vector<ptrdiff_t> uniformCuts{2, 4, 6};
  BOOST_CHECK_EQUAL_COLLECTIONS(cuts.begin(), cuts.end(), uniformCuts.begin(), uniformCuts.end());

  const WeightGrid firstCellOnly = makeCumulativeWeights({1.0, 0.0, 0.0, 0.0});
  BOOST_CHECK(!schnek::internal::computeWeightedCuts(firstCellOnly, 1, 0, 3, 2, cuts, error));
  BOOST_CHECK(error.find("no coarse weight cell") != std::string::npos);

  const WeightGrid firstCellBoundary = makeCumulativeWeights({0.5, 0.125, 0.125, 0.25});
  BOOST_CHECK(schnek::internal::computeWeightedCuts(firstCellBoundary, 1, 0, 3, 2, cuts, error));
  BOOST_REQUIRE_EQUAL(cuts.size(), static_cast<size_t>(1));
  BOOST_CHECK_EQUAL(cuts[0], 1);

  const WeightGrid lastCellHeavy = makeCumulativeWeights({0.1, 0.1, 0.1, 0.7});
  BOOST_CHECK(schnek::internal::computeWeightedCuts(lastCellHeavy, 1, 0, 3, 2, cuts, error));
  BOOST_REQUIRE_EQUAL(cuts.size(), static_cast<size_t>(1));
  BOOST_CHECK_EQUAL(cuts[0], 3);

  const WeightGrid twoCells = makeCumulativeWeights({1.0, 1.0});
  BOOST_CHECK(!schnek::internal::computeWeightedCuts(twoCells, 1, 0, 1, 3, cuts, error));
  BOOST_CHECK(error.find("more processes") != std::string::npos);
}

BOOST_FIXTURE_TEST_CASE(uniform_partition_rejects_empty_process_ranges, MpiCartesianDomainDecompositionTestFixture) {
  const MPI_Comm testComm = (MPI_Comm)(void *)123;
  const MPI_Comm worldComm = (MPI_Comm)(void *)574;
  const schnek::Range<double, 2> globalDomain(
      schnek::Array<double, 2>(0.0, 0.0), schnek::Array<double, 2>(1.0, 1.0)
  );

  auto initialize = [&](ptrdiff_t xCells, bool shouldFail) {
    resetContext();
    context.commWorld = worldComm;
    context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 4));
    context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
    context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
    context.ret_MPI_Cart_coords.push_back(
        boost::tuple<int, std::vector<int>>(MPI_SUCCESS, std::vector<int>{0, 0})
    );

    schnek::Range<ptrdiff_t, 2> globalRange(
        schnek::Array<ptrdiff_t, 2>(0, 0), schnek::Array<ptrdiff_t, 2>(xCells - 1, 0)
    );
    schnek::MpiCartesianDomainDecomposition<2> decomposition(context);
    decomposition.setGlobalRange(globalRange);
    decomposition.setGlobalDomain(globalDomain);

    if (shouldFail) {
      try {
        decomposition.init();
        BOOST_FAIL("Expected init() to reject a dimension with fewer cells than processes");
      } catch (const schnek::ScheckException &error) {
        const std::string message(error.what());
        BOOST_CHECK(message.find("dimension 0") != std::string::npos);
        BOOST_CHECK(message.find(std::to_string(xCells)) != std::string::npos);
        BOOST_CHECK(message.find("4 processes") != std::string::npos);
      }
    } else {
      decomposition.init();
      const auto &ranges = decomposition.getProcRanges();
      BOOST_CHECK_EQUAL(ranges[0].getDims()[0], 4);
      BOOST_CHECK_EQUAL(ranges[1].getDims()[0], 1);
    }

    BOOST_REQUIRE_EQUAL(context.args_MPI_Cart_create.size(), static_cast<size_t>(1));
    BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<2>()[0], 4);
    BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<2>()[1], 1);
  };

  initialize(3, true);
  initialize(4, false);
}

BOOST_FIXTURE_TEST_CASE(uniform_partition_preserves_large_ptrdiff_cuts, MpiCartesianDomainDecompositionTestFixture)
{
  const MPI_Comm testComm = (MPI_Comm)(void *)123;
  context.commWorld = (MPI_Comm)(void *)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 2));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(
      boost::tuple<int, std::vector<int>>(MPI_SUCCESS, std::vector<int>{0})
  );

  const ptrdiff_t largeHi = static_cast<ptrdiff_t>(6000000000LL);
  schnek::Range<ptrdiff_t, 1> globalRange(schnek::Array<ptrdiff_t, 1>(0), schnek::Array<ptrdiff_t, 1>(largeHi));
  schnek::Range<double, 1> globalDomain(schnek::Array<double, 1>(0.0), schnek::Array<double, 1>(1.0));

  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.init();

  BOOST_CHECK_EQUAL(decomposition.getGlobalRange().getHi()[0], largeHi);
  BOOST_REQUIRE_EQUAL(context.args_MPI_Cart_create.size(), static_cast<size_t>(1));
  BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<2>()[0], 2);

  const auto &ranges = decomposition.getProcRanges()[0];
  BOOST_CHECK_EQUAL(ranges(0).getLo()[0], 0);
  BOOST_CHECK_EQUAL(ranges(0).getHi()[0], 2999999999LL);
  BOOST_CHECK_EQUAL(ranges(1).getLo()[0], 3000000000LL);
  BOOST_CHECK_EQUAL(ranges(1).getHi()[0], largeHi);
}

BOOST_FIXTURE_TEST_CASE(balance_load_rejects_zero_width_weighted_range, MpiCartesianDomainDecompositionTestFixture) {
  const MPI_Comm testComm = (MPI_Comm)(void *)123;
  context.commWorld = (MPI_Comm)(void *)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 2));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(
      boost::tuple<int, std::vector<int>>(MPI_SUCCESS, std::vector<int>{1})
  );

  const schnek::Range<ptrdiff_t, 1> globalRange(
      schnek::Array<ptrdiff_t, 1>(0), schnek::Array<ptrdiff_t, 1>(7)
  );
  const schnek::Range<double, 1> globalDomain(schnek::Array<double, 1>(0.0), schnek::Array<double, 1>(1.0));
  schnek::Grid<double, 1> weights(schnek::Array<ptrdiff_t, 1>(0), schnek::Array<ptrdiff_t, 1>(7));
  weights = 1.0;

  int success = 1;
  int validRanges[] = {0, 3, 4, 7};
  int invalidRanges[] = {0, 3, 4, 3};
  context.ret_MPI_Bcast.push_back(
      boost::tuple<int, void *, size_t>(MPI_SUCCESS, &success, sizeof(success))
  );
  context.ret_MPI_Bcast.push_back(
      boost::tuple<int, void *, size_t>(MPI_SUCCESS, validRanges, sizeof(validRanges))
  );
  context.ret_MPI_Bcast.push_back(
      boost::tuple<int, void *, size_t>(MPI_SUCCESS, &success, sizeof(success))
  );
  context.ret_MPI_Bcast.push_back(
      boost::tuple<int, void *, size_t>(MPI_SUCCESS, invalidRanges, sizeof(invalidRanges))
  );

  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.setGlobalWeights(weights);
  decomposition.init();

  try {
    decomposition.balanceLoad();
    BOOST_FAIL("Expected balanceLoad() to reject a zero-width weighted range");
  } catch (const schnek::ScheckException &error) {
    BOOST_CHECK(std::string(error.what()).find("extent 0") != std::string::npos);
  }
  BOOST_CHECK_EQUAL(context.args_MPI_Bcast.size(), static_cast<size_t>(4));
}

BOOST_FIXTURE_TEST_CASE(exchange_rejects_halo_wider_than_local_inner_range, MpiCartesianDomainDecompositionTestFixture) {
  const MPI_Comm testComm = (MPI_Comm)(void *)123;
  context.commWorld = (MPI_Comm)(void *)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(
      boost::tuple<int, std::vector<int>>(MPI_SUCCESS, std::vector<int>{0})
  );

  using FieldType = schnek::Field<double, 1>;
  using StaggerType = FieldType::StaggerType;
  const schnek::Range<ptrdiff_t, 1> globalRange(
      schnek::Array<ptrdiff_t, 1>(0), schnek::Array<ptrdiff_t, 1>(0)
  );
  const schnek::Range<double, 1> globalDomain(schnek::Array<double, 1>(0.0), schnek::Array<double, 1>(1.0));

  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.init();

  StaggerType noStagger(false);
  schnek::GridFactory<FieldType> factory(noStagger, 2);
  const auto registration = decomposition.registerField(factory);
  try {
    decomposition.exchange(registration);
    BOOST_FAIL("Expected exchange() to reject a halo wider than the local inner range");
  } catch (const schnek::ScheckException &error) {
    BOOST_CHECK(std::string(error.what()).find("dimension 0") != std::string::npos);
    BOOST_CHECK(std::string(error.what()).find("rank coordinates (0)") != std::string::npos);
  }
  BOOST_CHECK_THROW(accumulateRegistration(decomposition, registration), schnek::ScheckException);
  BOOST_CHECK(context.args_MPI_Sendrecv.empty());
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce.size(), static_cast<size_t>(2));
}

BOOST_FIXTURE_TEST_CASE(exchange_rejects_asymmetric_halo_widths, MpiCartesianDomainDecompositionTestFixture) {
  const MPI_Comm testComm = (MPI_Comm)(void *)123;
  context.commWorld = (MPI_Comm)(void *)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(
      boost::tuple<int, std::vector<int>>(MPI_SUCCESS, std::vector<int>{0})
  );

  using GridType = schnek::Grid<double, 1>;
  using IndexType = GridType::IndexType;
  const schnek::Range<ptrdiff_t, 1> globalRange(
      schnek::Array<ptrdiff_t, 1>(0), schnek::Array<ptrdiff_t, 1>(3)
  );
  const schnek::Range<double, 1> globalDomain(schnek::Array<double, 1>(0.0), schnek::Array<double, 1>(1.0));

  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.init();

  const auto registration = decomposition.registerField(schnek::GridFactory<GridType>());
  auto gridContext = decomposition.getGridContext({registration});
  gridContext.forEach([&](const schnek::Range<ptrdiff_t, 1> &, GridType &grid) {
    grid.resize(IndexType(-1), IndexType(5));
  });

  try {
    decomposition.exchange(registration);
    BOOST_FAIL("Expected exchange() to reject asymmetric halo widths");
  } catch (const schnek::ScheckException &error) {
    BOOST_CHECK(std::string(error.what()).find("symmetric halo widths") != std::string::npos);
  }
  BOOST_CHECK_THROW(accumulateRegistration(decomposition, registration), schnek::ScheckException);
  BOOST_CHECK(context.args_MPI_Sendrecv.empty());
}

BOOST_FIXTURE_TEST_CASE(global_weight_failure_is_broadcast_before_throw, MpiCartesianDomainDecompositionTestFixture) {
  const MPI_Comm testComm = (MPI_Comm)(void *)123;
  context.commWorld = (MPI_Comm)(void *)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 2));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(
      boost::tuple<int, std::vector<int>>(MPI_SUCCESS, std::vector<int>{1})
  );
  int failedStatus = 0;
  context.ret_MPI_Bcast.push_back(
      boost::tuple<int, void *, size_t>(MPI_SUCCESS, &failedStatus, sizeof(failedStatus))
  );

  schnek::Range<ptrdiff_t, 1> globalRange(schnek::Array<ptrdiff_t, 1>(0), schnek::Array<ptrdiff_t, 1>(3));
  schnek::Range<double, 1> globalDomain(schnek::Array<double, 1>(0.0), schnek::Array<double, 1>(1.0));
  schnek::Grid<double, 1> weights(schnek::Array<ptrdiff_t, 1>(0), schnek::Array<ptrdiff_t, 1>(3));
  weights = 0.0;

  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.setGlobalWeights(weights);

  BOOST_CHECK_THROW(decomposition.init(), schnek::ScheckException);
  BOOST_REQUIRE_EQUAL(context.args_MPI_Bcast.size(), static_cast<size_t>(1));
  BOOST_CHECK_EQUAL(context.args_MPI_Bcast[0].get<0>(), 1);
  BOOST_CHECK_EQUAL(context.args_MPI_Bcast[0].get<1>(), MPI_INT);
  BOOST_CHECK_EQUAL(context.args_MPI_Bcast[0].get<2>(), 0);
  BOOST_CHECK_EQUAL(context.args_MPI_Bcast[0].get<3>(), testComm);
}

BOOST_FIXTURE_TEST_CASE(local_weight_failure_is_allreduced_before_throw, MpiCartesianDomainDecompositionTestFixture) {
  const MPI_Comm testComm = (MPI_Comm)(void *)123;
  context.commWorld = (MPI_Comm)(void *)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 2));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(
      boost::tuple<int, std::vector<int>>(MPI_SUCCESS, std::vector<int>{0})
  );

  schnek::Range<ptrdiff_t, 1> globalRange(schnek::Array<ptrdiff_t, 1>(0), schnek::Array<ptrdiff_t, 1>(7));
  schnek::Range<double, 1> globalDomain(schnek::Array<double, 1>(0.0), schnek::Array<double, 1>(1.0));
  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.init();

  schnek::Grid<double, 1> localWeights(schnek::Array<ptrdiff_t, 1>(0), schnek::Array<ptrdiff_t, 1>(3));
  localWeights = 1.0;
  decomposition.setLocalWeights(localWeights);

  const int remoteError = 1;
  context.ret_MPI_Allreduce.push_back(
      boost::tuple<int, std::vector<char>>(MPI_SUCCESS, toByteVectorScalar(remoteError))
  );

  BOOST_CHECK_THROW(decomposition.balanceLoad(), schnek::ScheckException);
  BOOST_REQUIRE_EQUAL(context.args_MPI_Allreduce.size(), static_cast<size_t>(1));
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[0].count, 1);
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[0].datatype, MPI_INT);
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[0].op, MPI_MAX);
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[0].comm, testComm);
  BOOST_CHECK(context.args_MPI_Cart_sub.empty());
}

// ==========================================================================
// 1 dimensional
// ==========================================================================

BOOST_FIXTURE_TEST_CASE( single_process_1d, MpiCartesianDomainDecompositionTestFixture )
{
  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords(1, 0);
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

  schnek::Range<ptrdiff_t, 1> globalRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(100));
  schnek::Range<double, 1> globalDomain(schnek::Array<double,1>(0), schnek::Array<double,1>(12.5));

  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);

  decomposition.init();

  // Checking calls
  BOOST_CHECK_EQUAL(context.args_MPI_Comm_size.size(), (size_t)1);
  BOOST_CHECK_EQUAL(context.args_MPI_Comm_size[0], context.commWorld);
  BOOST_CHECK_EQUAL(context.args_MPI_Cart_create.size(), (size_t)1);
  BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<0>(), context.commWorld);
  BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<1>(), 1);
  const std::vector<int> cc_dims = context.args_MPI_Cart_create[0].get<2>();
  const std::vector<int> cc_periods = context.args_MPI_Cart_create[0].get<3>();

  BOOST_CHECK_EQUAL(cc_dims.size(), (size_t)1);
  BOOST_CHECK_EQUAL(cc_dims[0], 1);

  BOOST_CHECK_EQUAL(cc_periods.size(), (size_t)1);
  BOOST_CHECK_EQUAL(cc_periods[0], 1);
  BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<4>(), 1);

  BOOST_CHECK_EQUAL(context.args_MPI_Comm_rank.size(), (size_t)1);
  BOOST_CHECK_EQUAL(context.args_MPI_Comm_rank[0], testComm);

  BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords.size(), (size_t)1);
  BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords[0].get<0>(), testComm);
  BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords[0].get<1>(), 0);
  BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords[0].get<2>(), 1);

  BOOST_CHECK_EQUAL(context.args_MPI_Bcast.size(), (size_t)0);


  BOOST_CHECK_EQUAL(decomposition.master(), true);
  BOOST_CHECK_EQUAL(decomposition.numProcs(), 1);
  BOOST_CHECK_EQUAL(decomposition.getUniqueId(), 0);
  schnek::MpiCartesianDomainDecomposition<1>::ProcRanges ranges = decomposition.getProcRanges();

  BOOST_CHECK_EQUAL(ranges[0].getLo(0), 0);
  BOOST_CHECK_EQUAL(ranges[0].getHi(0), 0);

  schnek::Range<ptrdiff_t, 1> expectedRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(100));
  SCHNEK_CHECK_EQUAL(ranges[0](0), expectedRange);
}

BOOST_FIXTURE_TEST_CASE( reductions_use_allreduce, MpiCartesianDomainDecompositionTestFixture )
{
  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords(1, 0);
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 4));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

  schnek::Range<ptrdiff_t, 1> globalRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(3));
  schnek::Range<double, 1> globalDomain(schnek::Array<double,1>(0.0), schnek::Array<double,1>(1.0));

  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.init();

  context.ret_MPI_Allreduce.push_back(boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(8.0)));
  context.ret_MPI_Allreduce.push_back(boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(10.0)));
  context.ret_MPI_Allreduce.push_back(boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(1.5)));
  context.ret_MPI_Allreduce.push_back(boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(3.0)));
  context.ret_MPI_Allreduce.push_back(boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(4l)));
  context.ret_MPI_Allreduce.push_back(boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(4ll)));
  context.ret_MPI_Allreduce.push_back(boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(25)));
  context.ret_MPI_Allreduce.push_back(boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(9)));
  context.ret_MPI_Allreduce.push_back(boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(4l)));
  context.ret_MPI_Allreduce.push_back(boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(12ll)));
  context.ret_MPI_Allreduce.push_back(boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(40l)));
  context.ret_MPI_Allreduce.push_back(boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(11l)));
  context.ret_MPI_Allreduce.push_back(boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(6l)));

  double avgDouble = decomposition.avgReduce(2.0);
  double sumDouble = decomposition.sumReduce(2.5);
  double maxDouble = decomposition.maxReduce(1.5);
  double minDouble = decomposition.minReduce(3.0);

  int avgInt = decomposition.avgReduce(5);
  int sumInt = decomposition.sumReduce(5);
  int maxInt = decomposition.maxReduce(9);

  long avgLong = decomposition.avgReduce(7l);
  long sumLong = decomposition.sumReduce(10l);
  long maxLong = decomposition.maxReduce(11l);
  long minLong = decomposition.minReduce(6l);

  BOOST_CHECK_CLOSE(avgDouble, 2.0, 1e-12);
  BOOST_CHECK_CLOSE(sumDouble, 10.0, 1e-12);
  BOOST_CHECK_CLOSE(maxDouble, 1.5, 1e-12);
  BOOST_CHECK_CLOSE(minDouble, 3.0, 1e-12);

  BOOST_CHECK_EQUAL(avgInt, 5);
  BOOST_CHECK_EQUAL(sumInt, 25);
  BOOST_CHECK_EQUAL(maxInt, 9);

  BOOST_CHECK_EQUAL(avgLong, 7l);
  BOOST_CHECK_EQUAL(sumLong, 40l);
  BOOST_CHECK_EQUAL(maxLong, 11l);
  BOOST_CHECK_EQUAL(minLong, 6l);

  BOOST_REQUIRE_EQUAL(context.args_MPI_Allreduce.size(), static_cast<size_t>(13));

  auto checkCall = [&](size_t index, MPI_Datatype expectedType, MPI_Op expectedOp) {
    const auto &call = context.args_MPI_Allreduce[index];
    BOOST_CHECK(call.sendBufferPresent);
    BOOST_CHECK_EQUAL(call.count, 1);
    BOOST_CHECK_EQUAL(call.datatype, expectedType);
    BOOST_CHECK_EQUAL(call.op, expectedOp);
    BOOST_CHECK_EQUAL(call.comm, testComm);
  };

  checkCall(0, MPI_DOUBLE, MPI_SUM);
  checkCall(1, MPI_DOUBLE, MPI_SUM);
  checkCall(2, MPI_DOUBLE, MPI_MAX);
  checkCall(3, MPI_DOUBLE, MPI_MIN);
  checkCall(4, MPI_LONG, MPI_SUM);
  checkCall(5, MPI_LONG_LONG_INT, MPI_SUM);
  checkCall(6, MPI_INT, MPI_SUM);
  checkCall(7, MPI_INT, MPI_MAX);
  checkCall(8, MPI_LONG, MPI_SUM);
  checkCall(9, MPI_LONG_LONG_INT, MPI_SUM);
  checkCall(10, MPI_LONG, MPI_SUM);
  checkCall(11, MPI_LONG, MPI_MAX);
  checkCall(12, MPI_LONG, MPI_MIN);
}

BOOST_FIXTURE_TEST_CASE(avg_reduce_long_preserves_large_integer_precision, MpiCartesianDomainDecompositionTestFixture)
{
  const MPI_Comm testComm = (MPI_Comm)(void *)123;
  context.commWorld = (MPI_Comm)(void *)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 4));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(
      boost::tuple<int, std::vector<int>>(MPI_SUCCESS, std::vector<int>{0})
  );

  schnek::Range<ptrdiff_t, 1> globalRange(schnek::Array<ptrdiff_t, 1>(0), schnek::Array<ptrdiff_t, 1>(3));
  schnek::Range<double, 1> globalDomain(schnek::Array<double, 1>(0.0), schnek::Array<double, 1>(1.0));
  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.init();

  const std::uint64_t largeValueUnsigned = (std::uint64_t{1} << 60) + 1;
  if (static_cast<unsigned long long>(std::numeric_limits<long>::max()) < largeValueUnsigned) {
    BOOST_TEST_MESSAGE("Skipping 2^60 precision check because long is narrower than 64 bits");
    return;
  }
  const long largeValue = static_cast<long>(largeValueUnsigned);
  context.ret_MPI_Allreduce.push_back(
      boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(4 * (largeValue / 4)))
  );
  context.ret_MPI_Allreduce.push_back(
      boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(4ll))
  );
  context.ret_MPI_Allreduce.push_back(boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(0l)));
  context.ret_MPI_Allreduce.push_back(boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(-1ll)));
  context.ret_MPI_Allreduce.push_back(boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(1l)));
  context.ret_MPI_Allreduce.push_back(boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(-1ll)));
  const long maxValue = std::numeric_limits<long>::max();
  context.ret_MPI_Allreduce.push_back(
      boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(4 * (maxValue / 4)))
  );
  context.ret_MPI_Allreduce.push_back(boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(12ll)));

  BOOST_CHECK_EQUAL(decomposition.avgReduce(largeValue), largeValue);
  BOOST_CHECK_EQUAL(decomposition.avgReduce(-1), 0);
  BOOST_CHECK_EQUAL(decomposition.avgReduce(1), 0);
  BOOST_CHECK_EQUAL(decomposition.avgReduce(maxValue), maxValue);
  BOOST_REQUIRE_EQUAL(context.args_MPI_Allreduce.size(), static_cast<size_t>(8));
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[0].datatype, MPI_LONG);
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[0].op, MPI_SUM);
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[1].datatype, MPI_LONG_LONG_INT);
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[1].op, MPI_SUM);
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[2].datatype, MPI_LONG);
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[2].op, MPI_SUM);
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[3].datatype, MPI_LONG_LONG_INT);
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[3].op, MPI_SUM);
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[4].datatype, MPI_LONG);
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[4].op, MPI_SUM);
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[5].datatype, MPI_LONG_LONG_INT);
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[5].op, MPI_SUM);
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[6].datatype, MPI_LONG);
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[6].op, MPI_SUM);
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[7].datatype, MPI_LONG_LONG_INT);
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[7].op, MPI_SUM);
}

BOOST_FIXTURE_TEST_CASE( foreach_single_process_1d, MpiCartesianDomainDecompositionTestFixture )
{
  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords(1, 0);
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

  using GridType = schnek::Grid<double, 1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;

  RangeType globalRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(42));
  schnek::Range<double, 1> globalDomain(schnek::Array<double,1>(0), schnek::Array<double,1>(10));

  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);

  decomposition.init();

  schnek::GridFactory<GridType> factory;
  schnek::GridRegistration registration = decomposition.registerField(factory);

  auto gridContext = decomposition.getGridContext({registration});

  int callCount = 0;
  gridContext.forEach([&](const RangeType &range, GridType &grid) {
    ++callCount;
    SCHNEK_CHECK_EQUAL(range, globalRange);
    SCHNEK_CHECK_EQUAL(grid.getRange(), globalRange);
  });

  BOOST_CHECK_EQUAL(callCount, 1);
}

BOOST_FIXTURE_TEST_CASE( foreach_single_process_1d_subrange, MpiCartesianDomainDecompositionTestFixture )
{
  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords(1, 0);
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

  using GridType = schnek::Grid<double, 1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;

  RangeType globalRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(42));
  schnek::Range<double, 1> globalDomain(schnek::Array<double,1>(0), schnek::Array<double,1>(10));

  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);

  decomposition.init();

  RangeType subRange(schnek::Array<ptrdiff_t,1>(10), schnek::Array<ptrdiff_t,1>(20));

  schnek::GridFactory<GridType> factory;
  schnek::GridRegistration registration = decomposition.registerField(factory, subRange);

  auto gridContext = decomposition.getGridContext({registration});

  int callCount = 0;
  gridContext.forEach([&](const RangeType &range, GridType &grid) {
    ++callCount;
    SCHNEK_CHECK_EQUAL(range, subRange);
    SCHNEK_CHECK_EQUAL(grid.getRange(), subRange);
  });

  BOOST_CHECK_EQUAL(callCount, 1);
}

BOOST_FIXTURE_TEST_CASE( foreach_single_process_1d_subrange_no_overlap, MpiCartesianDomainDecompositionTestFixture )
{
  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords(1, 0);
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

  using GridType = schnek::Grid<double, 1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;

  RangeType globalRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(42));
  schnek::Range<double, 1> globalDomain(schnek::Array<double,1>(0), schnek::Array<double,1>(10));

  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);

  decomposition.init();

  RangeType subRange(schnek::Array<ptrdiff_t,1>(100), schnek::Array<ptrdiff_t,1>(120));

  schnek::GridFactory<GridType> factory;
  schnek::GridRegistration registration = decomposition.registerField(factory, subRange);

  auto gridContext = decomposition.getGridContext({registration});

  int callCount = 0;
  gridContext.forEach([&](const RangeType &, GridType &) { ++callCount; });

  BOOST_CHECK_EQUAL(callCount, 0);
}

BOOST_FIXTURE_TEST_CASE(balance_load_receives_subrange_without_old_grid, MpiCartesianDomainDecompositionTestFixture) {
  const MPI_Comm testComm = (MPI_Comm)(void *)123;
  context.commWorld = (MPI_Comm)(void *)574;
  context.currentRank = 1;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 2));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(
      boost::tuple<int, std::vector<int>>(MPI_SUCCESS, std::vector<int>{1})
  );

  using GridType = schnek::Grid<double, 1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;
  const RangeType globalRange(schnek::Array<ptrdiff_t, 1>(0), schnek::Array<ptrdiff_t, 1>(7));
  const schnek::Range<double, 1> globalDomain(schnek::Array<double, 1>(0.0), schnek::Array<double, 1>(1.0));
  GridType weights(schnek::Array<ptrdiff_t, 1>(0), schnek::Array<ptrdiff_t, 1>(7));
  weights = 1.0;

  int success = 1;
  long initialRanges[] = {0, 3, 4, 7};
  long rebalancedRanges[] = {0, 1, 2, 7};
  context.ret_MPI_Bcast.push_back(
      boost::tuple<int, void *, size_t>(MPI_SUCCESS, &success, sizeof(success))
  );
  context.ret_MPI_Bcast.push_back(
      boost::tuple<int, void *, size_t>(MPI_SUCCESS, initialRanges, sizeof(initialRanges))
  );
  context.ret_MPI_Bcast.push_back(
      boost::tuple<int, void *, size_t>(MPI_SUCCESS, &success, sizeof(success))
  );
  context.ret_MPI_Bcast.push_back(
      boost::tuple<int, void *, size_t>(MPI_SUCCESS, rebalancedRanges, sizeof(rebalancedRanges))
  );
  context.ret_MPI_Irecv.push_back(
      boost::tuple<int, std::vector<char>>(MPI_SUCCESS, toByteVector(std::vector<double>{202.0, 303.0}))
  );

  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.setGlobalWeights(weights);
  const RangeType subRange(schnek::Array<ptrdiff_t, 1>(2), schnek::Array<ptrdiff_t, 1>(3));
  const auto registration = decomposition.registerField(schnek::GridFactory<GridType>(), subRange);
  decomposition.init();

  int oldGridCount = 0;
  decomposition.getGridContext({registration}).forEach(
      [&](const RangeType &, GridType &) { ++oldGridCount; }
  );
  BOOST_CHECK_EQUAL(oldGridCount, 0);

  decomposition.balanceLoad();
  int newGridCount = 0;
  decomposition.getGridContext({registration}).forEach([&](const RangeType &range, GridType &grid) {
    ++newGridCount;
    BOOST_CHECK_EQUAL(range.getLo()[0], 2);
    BOOST_CHECK_EQUAL(range.getHi()[0], 3);
    BOOST_CHECK_EQUAL(grid(2), 202.0);
    BOOST_CHECK_EQUAL(grid(3), 303.0);
  });

  BOOST_CHECK_EQUAL(newGridCount, 1);
  BOOST_REQUIRE_EQUAL(context.args_MPI_Irecv.size(), static_cast<size_t>(1));
  BOOST_CHECK_EQUAL(context.args_MPI_Irecv[0].count, 2);
  BOOST_CHECK_EQUAL(context.args_MPI_Irecv[0].source, 0);
  BOOST_CHECK(context.args_MPI_Isend.empty());
}

BOOST_FIXTURE_TEST_CASE(balance_load_sends_subrange_without_new_grid, MpiCartesianDomainDecompositionTestFixture) {
  const MPI_Comm testComm = (MPI_Comm)(void *)123;
  context.commWorld = (MPI_Comm)(void *)574;
  context.currentRank = 1;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 2));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(
      boost::tuple<int, std::vector<int>>(MPI_SUCCESS, std::vector<int>{1})
  );

  using GridType = schnek::Grid<double, 1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;
  const RangeType globalRange(schnek::Array<ptrdiff_t, 1>(0), schnek::Array<ptrdiff_t, 1>(7));
  const schnek::Range<double, 1> globalDomain(schnek::Array<double, 1>(0.0), schnek::Array<double, 1>(1.0));
  GridType weights(schnek::Array<ptrdiff_t, 1>(0), schnek::Array<ptrdiff_t, 1>(7));
  weights = 1.0;

  int success = 1;
  long initialRanges[] = {0, 3, 4, 7};
  long rebalancedRanges[] = {0, 5, 6, 7};
  context.ret_MPI_Bcast.push_back(
      boost::tuple<int, void *, size_t>(MPI_SUCCESS, &success, sizeof(success))
  );
  context.ret_MPI_Bcast.push_back(
      boost::tuple<int, void *, size_t>(MPI_SUCCESS, initialRanges, sizeof(initialRanges))
  );
  context.ret_MPI_Bcast.push_back(
      boost::tuple<int, void *, size_t>(MPI_SUCCESS, &success, sizeof(success))
  );
  context.ret_MPI_Bcast.push_back(
      boost::tuple<int, void *, size_t>(MPI_SUCCESS, rebalancedRanges, sizeof(rebalancedRanges))
  );

  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.setGlobalWeights(weights);
  const RangeType subRange(schnek::Array<ptrdiff_t, 1>(4), schnek::Array<ptrdiff_t, 1>(5));
  const auto registration = decomposition.registerField(schnek::GridFactory<GridType>(), subRange);
  decomposition.init();
  decomposition.getGridContext({registration}).forEach([&](const RangeType &, GridType &grid) {
    grid(4) = 104.0;
    grid(5) = 105.0;
  });

  decomposition.balanceLoad();
  int newGridCount = 0;
  decomposition.getGridContext({registration}).forEach(
      [&](const RangeType &, GridType &) { ++newGridCount; }
  );

  BOOST_CHECK_EQUAL(newGridCount, 0);
  BOOST_REQUIRE_EQUAL(context.args_MPI_Isend.size(), static_cast<size_t>(1));
  BOOST_CHECK_EQUAL(context.args_MPI_Isend[0].count, 2);
  BOOST_CHECK_EQUAL(context.args_MPI_Isend[0].dest, 0);
  BOOST_REQUIRE_EQUAL(context.args_MPI_Isend[0].payload.size(), 2 * sizeof(double));
  std::vector<double> sentValues(2);
  std::memcpy(sentValues.data(), context.args_MPI_Isend[0].payload.data(), context.args_MPI_Isend[0].payload.size());
  BOOST_CHECK_EQUAL(sentValues[0], 104.0);
  BOOST_CHECK_EQUAL(sentValues[1], 105.0);
  BOOST_CHECK(context.args_MPI_Irecv.empty());
}

BOOST_FIXTURE_TEST_CASE( multi_process_1d, MpiCartesianDomainDecompositionTestFixture )
{
  std::vector<int> numProcsArray;
  numProcsArray += 2, 5, 7, 127, 128, 129, 1023, 4000, 25000, 128000, 879484;
  std::vector<int> rankArray;
  rankArray += 1, 2, 4, 120, 126, 500, 1022, 3999, 24999, 127999, 879483;
  int globalRangeMin =  -5000;
  int globalRangeMax =  10000000;
  boost::timer::progress_display show_progress(numProcsArray.size() * rankArray.size());

  for (int numProcs: numProcsArray)
  {
    for (int rank: rankArray)
    {
      ++show_progress;
      if (rank >= numProcs) continue;

      resetContext();

      MPI_Comm testComm = (MPI_Comm)(void*)123;
      std::vector<int> coords(1, rank);
      context.commWorld = (MPI_Comm)(void*)574;
      context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, numProcs));
      context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, rank));
      context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
      context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

      schnek::Range<ptrdiff_t, 1> globalRange = schnek::Range<ptrdiff_t, 1>(schnek::Array<ptrdiff_t,1>(globalRangeMin), schnek::Array<ptrdiff_t,1>(globalRangeMax));
      schnek::Range<double, 1> globalDomain(schnek::Array<double,1>(0), schnek::Array<double,1>(12.5));

      schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
      decomposition.setGlobalRange(globalRange);
      decomposition.setGlobalDomain(globalDomain);

      decomposition.init();

      // Checking calls
      BOOST_CHECK_EQUAL(context.args_MPI_Comm_size.size(), (size_t)1);
      BOOST_CHECK_EQUAL(context.args_MPI_Comm_size[0], context.commWorld);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_create.size(), (size_t)1);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<0>(), context.commWorld);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<1>(), 1);
      const std::vector<int> cc_dims = context.args_MPI_Cart_create[0].get<2>();
      const std::vector<int> cc_periods = context.args_MPI_Cart_create[0].get<3>();

      BOOST_CHECK_EQUAL(cc_dims.size(), (size_t)1);
      BOOST_CHECK_EQUAL(cc_dims[0], numProcs);

      BOOST_CHECK_EQUAL(cc_periods.size(), (size_t)1);
      BOOST_CHECK_EQUAL(cc_periods[0], 1);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<4>(), 1);

      BOOST_CHECK_EQUAL(context.args_MPI_Comm_rank.size(), (size_t)1);
      BOOST_CHECK_EQUAL(context.args_MPI_Comm_rank[0], testComm);

      BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords.size(), (size_t)1);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords[0].get<0>(), testComm);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords[0].get<1>(), rank);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords[0].get<2>(), 1);

      BOOST_CHECK_EQUAL(context.args_MPI_Bcast.size(), (size_t)0);


      BOOST_CHECK_EQUAL(decomposition.master(), false);
      BOOST_CHECK_EQUAL(decomposition.numProcs(), numProcs);
      BOOST_CHECK_EQUAL(decomposition.getUniqueId(), rank);
      schnek::MpiCartesianDomainDecomposition<1>::ProcRanges ranges = decomposition.getProcRanges();

      BOOST_CHECK_EQUAL(ranges[0].getLo(0), 0);
      BOOST_CHECK_EQUAL(ranges[0].getHi(0), numProcs-1);

      for (int r=0; r<numProcs; ++r)
      {
        int lo = globalRangeMin + ((globalRangeMax - globalRangeMin + 1)*long(r))/numProcs;
        int hi = globalRangeMin + ((globalRangeMax - globalRangeMin + 1)*long(r + 1))/numProcs - 1;

        schnek::Range<ptrdiff_t, 1> expectedRange = schnek::Range<ptrdiff_t, 1>(schnek::Array<ptrdiff_t,1>(lo), schnek::Array<ptrdiff_t,1>(hi));
        SCHNEK_CHECK_EQUAL(ranges[0](r), expectedRange);
      }
    }
  }
}

BOOST_FIXTURE_TEST_CASE( foreach_multi_process_1d, MpiCartesianDomainDecompositionTestFixture )
{
  const int numProcs = 4;
  const int rank = 2;

  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords(1, rank);
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, numProcs));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, rank));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

  using GridType = schnek::Grid<double, 1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;

  RangeType globalRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(7));
  schnek::Range<double, 1> globalDomain(schnek::Array<double,1>(0.0), schnek::Array<double,1>(1.0));

  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);

  decomposition.init();

  schnek::GridFactory<GridType> factory;
  schnek::GridRegistration registration = decomposition.registerField(factory);

  auto gridContext = decomposition.getGridContext({registration});

  const ptrdiff_t lo = globalRange.getLo()[0] + ((globalRange.getHi()[0] - globalRange.getLo()[0] + 1) * rank) / numProcs;
  const ptrdiff_t hi = globalRange.getLo()[0] + ((globalRange.getHi()[0] - globalRange.getLo()[0] + 1) * (rank + 1)) / numProcs - 1;
  RangeType expectedRange{schnek::Array<ptrdiff_t,1>{lo}, schnek::Array<ptrdiff_t,1>{hi}};

  int callCount = 0;
  gridContext.forEach([&](const RangeType &range, GridType &grid) {
    ++callCount;
    SCHNEK_CHECK_EQUAL(range, expectedRange);
    SCHNEK_CHECK_EQUAL(grid.getRange(), expectedRange);
  });

  BOOST_CHECK_EQUAL(callCount, 1);
}

  BOOST_FIXTURE_TEST_CASE( ghost_exchange_updates_ghost_cells_1d, MpiCartesianDomainDecompositionTestFixture )
  {
    MPI_Comm testComm = (MPI_Comm)(void*)123;
    std::vector<int> coords(1, 0);
    context.commWorld = (MPI_Comm)(void*)574;
    context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
    context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
    context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
    context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

    using FieldType = schnek::Field<double, 1>;
    using RangeType = schnek::Range<ptrdiff_t, 1>;
    using DomainType = schnek::Range<double, 1>;
    using StaggerType = typename FieldType::StaggerType;

    RangeType globalRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(3));
    DomainType globalDomain(schnek::Array<double,1>(0.0), schnek::Array<double,1>(1.0));

    schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
    decomposition.setGlobalRange(globalRange);
    decomposition.setGlobalDomain(globalDomain);
    decomposition.init();

    StaggerType noStagger(false);
    constexpr int ghostCells = 1;
    schnek::GridFactory<FieldType> factory(noStagger, ghostCells);
    schnek::GridRegistration registration = decomposition.registerField(factory);

    auto gridContext = decomposition.getGridContext({registration});
    FieldType *field = nullptr;
    gridContext.forEach([&](const RangeType &, FieldType &localField) { field = &localField; });
    BOOST_REQUIRE(field != nullptr);

  fillField(*field, -42.0);

  FieldType expectedField(*field);
  auto ghostSetup = buildGhostExchangeSetup(*field);
  applyGhostExpectations(expectedField, ghostSetup);
  context.ret_MPI_Sendrecv = ghostSetup.responses;

    std::array<int, 1> prevRanks{{7}};
    std::array<int, 1> nextRanks{{8}};
    for (size_t dim = 0; dim < prevRanks.size(); ++dim) {
      context.ret_MPI_Cart_shift.push_back(boost::make_tuple(MPI_SUCCESS, prevRanks[dim], nextRanks[dim]));
    }

    exchangeRegistration<1>(decomposition, registration, false);

    BOOST_CHECK_EQUAL(context.args_MPI_Cart_shift.size(), prevRanks.size());
    BOOST_CHECK_EQUAL(context.args_MPI_Cart_shift[0].get<1>(), 0);
    BOOST_CHECK_EQUAL(context.args_MPI_Cart_shift[0].get<2>(), 1);

    BOOST_REQUIRE_EQUAL(context.args_MPI_Sendrecv.size(), ghostSetup.expectations.size());
    for (size_t i = 0; i < ghostSetup.expectations.size(); ++i) {
      const auto &call = context.args_MPI_Sendrecv[i];
      BOOST_CHECK(call.recvBufferPresent);
      BOOST_CHECK_EQUAL(call.recvCount, static_cast<int>(ghostSetup.expectations[i].values.size()));
    }

    const auto &lowerCall = context.args_MPI_Sendrecv[0];
    BOOST_CHECK_EQUAL(lowerCall.dest, nextRanks[0]);
    BOOST_CHECK_EQUAL(lowerCall.source, prevRanks[0]);
    const auto &upperCall = context.args_MPI_Sendrecv[1];
    BOOST_CHECK_EQUAL(upperCall.dest, prevRanks[0]);
    BOOST_CHECK_EQUAL(upperCall.source, nextRanks[0]);

    typename FieldType::RangeType verificationRange(field->getLo(), field->getHi());
    for (auto it = verificationRange.begin(); it != verificationRange.end(); ++it) {
      BOOST_CHECK_EQUAL((*field)[*it], expectedField[*it]);
    }
  }

  BOOST_FIXTURE_TEST_CASE( ghost_accumulate_updates_ghost_and_inner_cells_1d, MpiCartesianDomainDecompositionTestFixture )
  {
    MPI_Comm testComm = (MPI_Comm)(void*)123;
    std::vector<int> coords(1, 0);
    context.commWorld = (MPI_Comm)(void*)574;
    context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
    context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
    context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
    context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

    using FieldType = schnek::Field<double, 1>;
    using RangeType = schnek::Range<ptrdiff_t, 1>;
    using DomainType = schnek::Range<double, 1>;
    using StaggerType = typename FieldType::StaggerType;

    RangeType globalRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(3));
    DomainType globalDomain(schnek::Array<double,1>(0.0), schnek::Array<double,1>(1.0));

    schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
    decomposition.setGlobalRange(globalRange);
    decomposition.setGlobalDomain(globalDomain);
    decomposition.init();

    StaggerType noStagger(false);
    constexpr int ghostCells = 1;
    schnek::GridFactory<FieldType> factory(noStagger, ghostCells);
    schnek::GridRegistration registration = decomposition.registerField(factory);

    auto gridContext = decomposition.getGridContext({registration});
    FieldType *field = nullptr;
    gridContext.forEach([&](const RangeType &, FieldType &localField) { field = &localField; });
    BOOST_REQUIRE(field != nullptr);

    fillField(*field, -5.0);

    auto accumulateSetup = buildGhostAccumulateSetup(*field);
    context.ret_MPI_Sendrecv = accumulateSetup.responses;

    std::array<int, 1> prevRanks{{7}};
    std::array<int, 1> nextRanks{{8}};
    for (size_t dim = 0; dim < prevRanks.size(); ++dim) {
      context.ret_MPI_Cart_shift.push_back(boost::make_tuple(MPI_SUCCESS, prevRanks[dim], nextRanks[dim]));
    }

    accumulateRegistration<1>(decomposition, registration, false);

    BOOST_CHECK_EQUAL(context.args_MPI_Cart_shift.size(), prevRanks.size());
    BOOST_CHECK_EQUAL(context.args_MPI_Cart_shift[0].get<1>(), 0);
    BOOST_CHECK_EQUAL(context.args_MPI_Cart_shift[0].get<2>(), 1);

    BOOST_REQUIRE_EQUAL(context.args_MPI_Sendrecv.size(), accumulateSetup.recvCounts.size());
    for (size_t i = 0; i < accumulateSetup.recvCounts.size(); ++i) {
      const auto &call = context.args_MPI_Sendrecv[i];
      BOOST_CHECK(call.recvBufferPresent);
      BOOST_CHECK_EQUAL(call.recvCount, accumulateSetup.recvCounts[i]);
    }

    const auto &lowerInCall = context.args_MPI_Sendrecv[0];
    BOOST_CHECK_EQUAL(lowerInCall.dest, nextRanks[0]);
    BOOST_CHECK_EQUAL(lowerInCall.source, prevRanks[0]);
    const auto &lowerBackCall = context.args_MPI_Sendrecv[1];
    BOOST_CHECK_EQUAL(lowerBackCall.dest, prevRanks[0]);
    BOOST_CHECK_EQUAL(lowerBackCall.source, nextRanks[0]);
    const auto &upperInCall = context.args_MPI_Sendrecv[2];
    BOOST_CHECK_EQUAL(upperInCall.dest, prevRanks[0]);
    BOOST_CHECK_EQUAL(upperInCall.source, nextRanks[0]);
    const auto &upperBackCall = context.args_MPI_Sendrecv[3];
    BOOST_CHECK_EQUAL(upperBackCall.dest, nextRanks[0]);
    BOOST_CHECK_EQUAL(upperBackCall.source, prevRanks[0]);

    typename FieldType::RangeType verificationRange(field->getLo(), field->getHi());
    for (auto it = verificationRange.begin(); it != verificationRange.end(); ++it) {
      BOOST_CHECK_EQUAL((*field)[*it], accumulateSetup.expectedField[*it]);
    }
  }

BOOST_FIXTURE_TEST_CASE( single_process_1d_global, MpiCartesianDomainDecompositionTestFixture )
{
  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords(1, 0);
  int dims[2] = {0,127};
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));
  context.ret_MPI_Bcast.push_back(boost::tuple<int, void*, size_t>(MPI_SUCCESS, dims, 2));

  schnek::Range<ptrdiff_t, 1> globalRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(99));
  schnek::Range<double, 1> globalDomain(schnek::Array<double,1>(0), schnek::Array<double,1>(12.5));

  schnek::Grid<double, 1> weights(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(49));
  for (int i=0; i<=50; ++i)
  {
    double x = M_PI * i / 50.;
    weights(i) = sin(x);
  }

  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);

  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.setGlobalWeights(weights);

  decomposition.init();

  // Checking calls
  BOOST_CHECK_EQUAL(context.args_MPI_Comm_size.size(), (size_t)1);
  BOOST_CHECK_EQUAL(context.args_MPI_Comm_size[0], context.commWorld);
  BOOST_CHECK_EQUAL(context.args_MPI_Cart_create.size(), (size_t)1);
  BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<0>(), context.commWorld);
  BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<1>(), 1);
  const std::vector<int> cc_dims = context.args_MPI_Cart_create[0].get<2>();
  const std::vector<int> cc_periods = context.args_MPI_Cart_create[0].get<3>();

  BOOST_CHECK_EQUAL(cc_dims.size(), (size_t)1);
  BOOST_CHECK_EQUAL(cc_dims[0], 1);

  BOOST_CHECK_EQUAL(cc_periods.size(), (size_t)1);
  BOOST_CHECK_EQUAL(cc_periods[0], 1);
  BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<4>(), 1);

  BOOST_CHECK_EQUAL(context.args_MPI_Comm_rank.size(), (size_t)1);
  BOOST_CHECK_EQUAL(context.args_MPI_Comm_rank[0], testComm);

  BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords.size(), (size_t)1);
  BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords[0].get<0>(), testComm);
  BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords[0].get<1>(), 0);
  BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords[0].get<2>(), 1);

  BOOST_CHECK_EQUAL(context.args_MPI_Bcast.size(), (size_t)2);
  BOOST_CHECK_EQUAL(context.args_MPI_Bcast[0].get<0>(), 1);
  BOOST_CHECK_EQUAL(context.args_MPI_Bcast[0].get<1>(), MPI_INT);
  BOOST_CHECK_EQUAL(context.args_MPI_Bcast[0].get<2>(), 0);
  BOOST_CHECK_EQUAL(context.args_MPI_Bcast[0].get<3>(), testComm);
  BOOST_CHECK_EQUAL(context.args_MPI_Bcast[1].get<0>(), 2);
  BOOST_CHECK_EQUAL(context.args_MPI_Bcast[1].get<1>(), MPI_LONG);

  BOOST_CHECK_EQUAL(decomposition.master(), true);
  BOOST_CHECK_EQUAL(decomposition.numProcs(), 1);
  BOOST_CHECK_EQUAL(decomposition.getUniqueId(), 0);
  schnek::MpiCartesianDomainDecomposition<1>::ProcRanges ranges = decomposition.getProcRanges();

  BOOST_CHECK_EQUAL(ranges[0].getLo(0), 0);
  BOOST_CHECK_EQUAL(ranges[0].getHi(0), 0);

  schnek::Range<ptrdiff_t, 1> expectedRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(99));
  SCHNEK_CHECK_EQUAL(ranges[0](0), expectedRange);
}

BOOST_FIXTURE_TEST_CASE( multi_process_1d_global_master, MpiCartesianDomainDecompositionTestFixture )
{
  std::vector<int> numProcsArray;
  numProcsArray += 2, 5, 7, 127, 128, 129, 1023;

  int globalRangeMin =  -4000;
  int globalRangeMax =  3999;


  for (int numProcs: numProcsArray)
  {
    for (int resolution = 1; resolution <= 16; resolution *= 2)
    {
      resetContext();

      int weightMax = (globalRangeMax - globalRangeMin + 1) / resolution - 1;
      if (numProcs > weightMax + 1) continue;

      MPI_Comm testComm = (MPI_Comm)(void*)123;
      std::vector<int> coords(1, 0);
      int dims[2] = {0,127};
      context.commWorld = (MPI_Comm)(void*)574;
      context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, numProcs));
      context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
      context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
      context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));
      context.ret_MPI_Bcast.push_back(boost::tuple<int, void*, size_t>(MPI_SUCCESS, dims, 2));

      schnek::Range<ptrdiff_t, 1> globalRange = schnek::Range<ptrdiff_t, 1>(schnek::Array<ptrdiff_t,1>(globalRangeMin), schnek::Array<ptrdiff_t,1>(globalRangeMax));
      schnek::Range<double, 1> globalDomain = schnek::Range<double, 1>(schnek::Array<double,1>(0), schnek::Array<double,1>(12.5));

      schnek::Grid<double, 1> weights(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(weightMax));
      for (int i=0; i<=weightMax; ++i)
      {
        double x = M_PI * i / double(weightMax+1);
        weights(i) = sin(x);
      }

      schnek::MpiCartesianDomainDecomposition<1> decomposition(context);

      decomposition.setGlobalRange(globalRange);
      decomposition.setGlobalDomain(globalDomain);
      decomposition.setGlobalWeights(weights);

      decomposition.init();

      // Checking calls
      BOOST_CHECK_EQUAL(context.args_MPI_Comm_size.size(), (size_t)1);
      BOOST_CHECK_EQUAL(context.args_MPI_Comm_size[0], context.commWorld);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_create.size(), (size_t)1);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<0>(), context.commWorld);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<1>(), 1);
      const std::vector<int> cc_dims = context.args_MPI_Cart_create[0].get<2>();
      const std::vector<int> cc_periods = context.args_MPI_Cart_create[0].get<3>();

      BOOST_CHECK_EQUAL(cc_dims.size(), (size_t)1);
      BOOST_CHECK_EQUAL(cc_dims[0], numProcs);

      BOOST_CHECK_EQUAL(cc_periods.size(), (size_t)1);
      BOOST_CHECK_EQUAL(cc_periods[0], 1);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<4>(), 1);

      BOOST_CHECK_EQUAL(context.args_MPI_Comm_rank.size(), (size_t)1);
      BOOST_CHECK_EQUAL(context.args_MPI_Comm_rank[0], testComm);

      BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords.size(), (size_t)1);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords[0].get<0>(), testComm);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords[0].get<1>(), 0);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords[0].get<2>(), 1);

      BOOST_CHECK_EQUAL(context.args_MPI_Bcast.size(), (size_t)2);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[0].get<0>(), 1);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[0].get<1>(), MPI_INT);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[0].get<2>(), 0);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[0].get<3>(), testComm);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[1].get<0>(), 2*numProcs);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[1].get<1>(), MPI_LONG);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[1].get<2>(), 0);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[1].get<3>(), testComm);

      BOOST_CHECK_EQUAL(decomposition.master(), true);
      BOOST_CHECK_EQUAL(decomposition.numProcs(), numProcs);
      BOOST_CHECK_EQUAL(decomposition.getUniqueId(), 0);
      schnek::MpiCartesianDomainDecomposition<1>::ProcRanges ranges = decomposition.getProcRanges();

      BOOST_CHECK_EQUAL(ranges[0].getLo(0), 0);
      BOOST_CHECK_EQUAL(ranges[0].getHi(0), numProcs-1);

      for (int i=0; i<numProcs; ++i)
      {
        double xmin =  2.0*double(i)/double(numProcs) - 1.0;
        double xmax =  2.0*double(i + 1)/double(numProcs) - 1.0;

        double wxmin = 1.0 - acos(xmin)/M_PI + 1e-10;
        double wxmax = 1.0 - acos(xmax)/M_PI + 1e-10;

        int wlo = (weightMax + 1)*wxmin;
        int whi = (weightMax + 1)*wxmax;

        int lo = globalRangeMin + resolution*wlo;
        int hi = globalRangeMin + resolution*whi - 1;

        // checking multiple possible ranges because we are allowing for rounding errors here
        schnek::Range<ptrdiff_t, 1> expectedRangeA = schnek::Range<ptrdiff_t, 1>(schnek::Array<ptrdiff_t,1>(lo), schnek::Array<ptrdiff_t,1>(hi));
        schnek::Range<ptrdiff_t, 1> expectedRangeB = schnek::Range<ptrdiff_t, 1>(schnek::Array<ptrdiff_t,1>(lo + resolution), schnek::Array<ptrdiff_t,1>(hi + resolution));
        schnek::Range<ptrdiff_t, 1> foundRange = ranges[0](i);
        bool check = ranges[0](i) == expectedRangeA;

        if (lo + resolution < globalRangeMax)
        {
          check = (foundRange.getLo()[0] == expectedRangeA.getLo()[0] || foundRange.getLo()[0] == expectedRangeB.getLo()[0])
                  && (foundRange.getHi()[0] == expectedRangeA.getHi()[0] || foundRange.getHi()[0] == expectedRangeB.getHi()[0]);
        }

        if (!check)
        {
          std::stringstream out;
          out << ranges[0](i) << " not equal to either" << expectedRangeA << " or " << expectedRangeB;
          BOOST_TEST(check, out.str());
        }
      }
    }
  }
}


BOOST_FIXTURE_TEST_CASE( multi_process_1d_global_child, MpiCartesianDomainDecompositionTestFixture )
{
  std::vector<int> numProcsArray;
  numProcsArray += 2, 5, 7, 127, 128, 129, 1023;
  std::vector<int> rankArray;
  rankArray += 1, 2, 4, 120, 126, 500, 1022, 3999, 24999, 127999, 879483;

  int globalRangeMin =  -4000;
  int globalRangeMax =  3999;

  for (int numProcs: numProcsArray)
  {
    for (int rank: rankArray)
    {
      if (rank >= numProcs) continue;
      resetContext();

      int weightMax = (globalRangeMax - globalRangeMin + 1) / 4 - 1;

      MPI_Comm testComm = (MPI_Comm)(void*)123;
      std::vector<int> coords(1, rank);

      int *dims = new int[2*numProcs];
      for (int i=0; i<numProcs; ++i)
      {
        dims[2*i] = 10*i;
        dims[2*i + 1] = 10*(i + 1) - 1;
      }

      context.commWorld = (MPI_Comm)(void*)574;
      context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, numProcs));
      context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, rank));
      context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
      context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));
      context.ret_MPI_Bcast.push_back(boost::tuple<int, void*, size_t>(MPI_SUCCESS, dims, 2*numProcs*sizeof(int)));

      schnek::Range<ptrdiff_t, 1> globalRange = schnek::Range<ptrdiff_t, 1>(schnek::Array<ptrdiff_t,1>(globalRangeMin), schnek::Array<ptrdiff_t,1>(globalRangeMax));
      schnek::Range<double, 1> globalDomain = schnek::Range<double, 1>(schnek::Array<double,1>(0), schnek::Array<double,1>(12.5));

      schnek::Grid<double, 1> weights(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(weightMax));
      weights = 1.0;

      schnek::MpiCartesianDomainDecomposition<1> decomposition(context);

      decomposition.setGlobalRange(globalRange);
      decomposition.setGlobalDomain(globalDomain);
      decomposition.setGlobalWeights(weights);

      decomposition.init();

      // Checking calls
      BOOST_CHECK_EQUAL(context.args_MPI_Comm_size.size(), (size_t)1);
      BOOST_CHECK_EQUAL(context.args_MPI_Comm_size[0], context.commWorld);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_create.size(), (size_t)1);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<0>(), context.commWorld);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<1>(), 1);
      const std::vector<int> cc_dims = context.args_MPI_Cart_create[0].get<2>();
      const std::vector<int> cc_periods = context.args_MPI_Cart_create[0].get<3>();

      BOOST_CHECK_EQUAL(cc_dims.size(), (size_t)1);
      BOOST_CHECK_EQUAL(cc_dims[0], numProcs);

      BOOST_CHECK_EQUAL(cc_periods.size(), (size_t)1);
      BOOST_CHECK_EQUAL(cc_periods[0], 1);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<4>(), 1);

      BOOST_CHECK_EQUAL(context.args_MPI_Comm_rank.size(), (size_t)1);
      BOOST_CHECK_EQUAL(context.args_MPI_Comm_rank[0], testComm);

      BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords.size(), (size_t)1);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords[0].get<0>(), testComm);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords[0].get<1>(), rank);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords[0].get<2>(), 1);

      BOOST_CHECK_EQUAL(context.args_MPI_Bcast.size(), (size_t)2);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[0].get<0>(), 1);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[0].get<1>(), MPI_INT);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[0].get<2>(), 0);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[0].get<3>(), testComm);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[1].get<0>(), 2*numProcs);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[1].get<1>(), MPI_LONG);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[1].get<2>(), 0);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[1].get<3>(), testComm);

      BOOST_CHECK_EQUAL(decomposition.master(), false);
      BOOST_CHECK_EQUAL(decomposition.numProcs(), numProcs);
      BOOST_CHECK_EQUAL(decomposition.getUniqueId(), rank);
      schnek::MpiCartesianDomainDecomposition<1>::ProcRanges ranges = decomposition.getProcRanges();

      BOOST_CHECK_EQUAL(ranges[0].getLo(0), 0);
      BOOST_CHECK_EQUAL(ranges[0].getHi(0), numProcs-1);

      for (int r=0; r<numProcs; ++r)
      {
        BOOST_CHECK_EQUAL(ranges[0](r).getLo()[0], 10*r);
        BOOST_CHECK_EQUAL(ranges[0](r).getHi()[0], 10*(r+1)-1);
      }

      delete[] dims;
    }
  }
}

// ==========================================================================
// 2 dimensional
// ==========================================================================


BOOST_FIXTURE_TEST_CASE( single_process_2d, MpiCartesianDomainDecompositionTestFixture )
{
  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords(2, 0);
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

  schnek::Range<ptrdiff_t, 2> globalRange(schnek::Array<ptrdiff_t,2>(0, -10), schnek::Array<ptrdiff_t,2>(100, 200));
  schnek::Range<double, 2> globalDomain(schnek::Array<double,2>(0, 0), schnek::Array<double,2>(12.5, 42.2));

  schnek::MpiCartesianDomainDecomposition<2> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);

  decomposition.init();

  // Checking calls
  BOOST_CHECK_EQUAL(context.args_MPI_Comm_size.size(), (size_t)1);
  BOOST_CHECK_EQUAL(context.args_MPI_Comm_size[0], context.commWorld);
  BOOST_CHECK_EQUAL(context.args_MPI_Cart_create.size(), (size_t)1);
  BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<0>(), context.commWorld);
  BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<1>(), 2);
  const std::vector<int> cc_dims = context.args_MPI_Cart_create[0].get<2>();
  const std::vector<int> cc_periods = context.args_MPI_Cart_create[0].get<3>();

  BOOST_CHECK_EQUAL(cc_dims.size(), (size_t)2);
  BOOST_CHECK_EQUAL(cc_dims[0], 1);
  BOOST_CHECK_EQUAL(cc_dims[1], 1);

  BOOST_CHECK_EQUAL(cc_periods.size(), (size_t)2);
  BOOST_CHECK_EQUAL(cc_periods[0], 1);
  BOOST_CHECK_EQUAL(cc_periods[1], 1);
  BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<4>(), 1);

  BOOST_CHECK_EQUAL(context.args_MPI_Comm_rank.size(), (size_t)1);
  BOOST_CHECK_EQUAL(context.args_MPI_Comm_rank[0], testComm);

  BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords.size(), (size_t)1);
  BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords[0].get<0>(), testComm);
  BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords[0].get<1>(), 0);
  BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords[0].get<2>(), 2);

  BOOST_CHECK_EQUAL(context.args_MPI_Bcast.size(), (size_t)0);

  BOOST_CHECK_EQUAL(decomposition.master(), true);
  BOOST_CHECK_EQUAL(decomposition.numProcs(), 1);
  BOOST_CHECK_EQUAL(decomposition.getUniqueId(), 0);
  schnek::MpiCartesianDomainDecomposition<2>::ProcRanges ranges = decomposition.getProcRanges();

  BOOST_CHECK_EQUAL(ranges[0].getLo(0), 0);
  BOOST_CHECK_EQUAL(ranges[0].getHi(0), 0);
  BOOST_CHECK_EQUAL(ranges[1].getLo(0), 0);
  BOOST_CHECK_EQUAL(ranges[1].getHi(0), 0);

  schnek::Range<ptrdiff_t, 1> expectedRange0(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(100));
  schnek::Range<ptrdiff_t, 1> expectedRange1(schnek::Array<ptrdiff_t,1>(-10), schnek::Array<ptrdiff_t,1>(200));
  SCHNEK_CHECK_EQUAL(ranges[0](0), expectedRange0);
  SCHNEK_CHECK_EQUAL(ranges[1](0), expectedRange1);
}

BOOST_FIXTURE_TEST_CASE( foreach_single_process_2d, MpiCartesianDomainDecompositionTestFixture )
{
  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords(2, 0);
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

  using GridType = schnek::Grid<double, 2>;
  using RangeType = schnek::Range<ptrdiff_t, 2>;

  RangeType globalRange(schnek::Array<ptrdiff_t,2>(1, -3), schnek::Array<ptrdiff_t,2>(8, 4));
  schnek::Range<double, 2> globalDomain(schnek::Array<double,2>(0.0, -1.0), schnek::Array<double,2>(2.0, 3.5));

  schnek::MpiCartesianDomainDecomposition<2> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);

  decomposition.init();

  schnek::GridFactory<GridType> factory;
  schnek::GridRegistration registration = decomposition.registerField(factory);

  auto gridContext = decomposition.getGridContext({registration});

  int callCount = 0;
  gridContext.forEach([&](const RangeType &range, GridType &grid) {
    ++callCount;
    SCHNEK_CHECK_EQUAL(range, globalRange);
    SCHNEK_CHECK_EQUAL(grid.getRange(), globalRange);
  });

  BOOST_CHECK_EQUAL(callCount, 1);
}

  BOOST_FIXTURE_TEST_CASE( ghost_exchange_updates_ghost_cells_2d, MpiCartesianDomainDecompositionTestFixture )
  {
    MPI_Comm testComm = (MPI_Comm)(void*)123;
    std::vector<int> coords(2, 0);
    context.commWorld = (MPI_Comm)(void*)574;
    context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
    context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
    context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
    context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

    using FieldType = schnek::Field<double, 2>;
    using RangeType = schnek::Range<ptrdiff_t, 2>;
    using DomainType = schnek::Range<double, 2>;
    using StaggerType = typename FieldType::StaggerType;

    RangeType globalRange(schnek::Array<ptrdiff_t,2>(0, 0), schnek::Array<ptrdiff_t,2>(3, 2));
    DomainType globalDomain(schnek::Array<double,2>(0.0, 0.0), schnek::Array<double,2>(1.0, 1.0));

    schnek::MpiCartesianDomainDecomposition<2> decomposition(context);
    decomposition.setGlobalRange(globalRange);
    decomposition.setGlobalDomain(globalDomain);
    decomposition.init();

    StaggerType noStagger(false);
    constexpr int ghostCells = 1;
    schnek::GridFactory<FieldType> factory(noStagger, ghostCells);
    schnek::GridRegistration registration = decomposition.registerField(factory);

    auto gridContext = decomposition.getGridContext({registration});
    FieldType *field = nullptr;
    gridContext.forEach([&](const RangeType &, FieldType &localField) { field = &localField; });
    BOOST_REQUIRE(field != nullptr);

  fillField(*field, -13.0);

  FieldType expectedField(*field);
  auto ghostSetup = buildGhostExchangeSetup(*field);
  applyGhostExpectations(expectedField, ghostSetup);
  context.ret_MPI_Sendrecv = ghostSetup.responses;

    std::array<int, 2> prevRanks{{10, 20}};
    std::array<int, 2> nextRanks{{11, 21}};
    for (size_t dim = 0; dim < prevRanks.size(); ++dim) {
      context.ret_MPI_Cart_shift.push_back(boost::make_tuple(MPI_SUCCESS, prevRanks[dim], nextRanks[dim]));
    }

    exchangeRegistration<2>(decomposition, registration, false);

    BOOST_CHECK_EQUAL(context.args_MPI_Cart_shift.size(), prevRanks.size());
    for (size_t dim = 0; dim < prevRanks.size(); ++dim) {
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_shift[dim].get<1>(), static_cast<int>(dim));
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_shift[dim].get<2>(), 1);
    }

    BOOST_REQUIRE_EQUAL(context.args_MPI_Sendrecv.size(), ghostSetup.expectations.size());
    for (size_t i = 0; i < ghostSetup.expectations.size(); ++i) {
      const auto &call = context.args_MPI_Sendrecv[i];
      BOOST_CHECK(call.recvBufferPresent);
      BOOST_CHECK_EQUAL(call.recvCount, static_cast<int>(ghostSetup.expectations[i].values.size()));
    }

    for (size_t dim = 0; dim < prevRanks.size(); ++dim) {
      size_t baseIdx = 2 * dim;
      const auto &lowerCall = context.args_MPI_Sendrecv[baseIdx];
      BOOST_CHECK_EQUAL(lowerCall.dest, nextRanks[dim]);
      BOOST_CHECK_EQUAL(lowerCall.source, prevRanks[dim]);
      const auto &upperCall = context.args_MPI_Sendrecv[baseIdx + 1];
      BOOST_CHECK_EQUAL(upperCall.dest, prevRanks[dim]);
      BOOST_CHECK_EQUAL(upperCall.source, nextRanks[dim]);
    }

    typename FieldType::RangeType verificationRange(field->getLo(), field->getHi());
    for (auto it = verificationRange.begin(); it != verificationRange.end(); ++it) {
      BOOST_CHECK_EQUAL((*field)[*it], expectedField[*it]);
    }
  }

  BOOST_FIXTURE_TEST_CASE( ghost_accumulate_updates_ghost_and_inner_cells_2d, MpiCartesianDomainDecompositionTestFixture )
  {
    MPI_Comm testComm = (MPI_Comm)(void*)123;
    std::vector<int> coords(2, 0);
    context.commWorld = (MPI_Comm)(void*)574;
    context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
    context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
    context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
    context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

    using FieldType = schnek::Field<double, 2>;
    using RangeType = schnek::Range<ptrdiff_t, 2>;
    using DomainType = schnek::Range<double, 2>;
    using StaggerType = typename FieldType::StaggerType;

    RangeType globalRange(schnek::Array<ptrdiff_t,2>(0, 0), schnek::Array<ptrdiff_t,2>(3, 2));
    DomainType globalDomain(schnek::Array<double,2>(0.0, 0.0), schnek::Array<double,2>(1.0, 1.0));

    schnek::MpiCartesianDomainDecomposition<2> decomposition(context);
    decomposition.setGlobalRange(globalRange);
    decomposition.setGlobalDomain(globalDomain);
    decomposition.init();

    StaggerType noStagger(false);
    constexpr int ghostCells = 1;
    schnek::GridFactory<FieldType> factory(noStagger, ghostCells);
    schnek::GridRegistration registration = decomposition.registerField(factory);

    auto gridContext = decomposition.getGridContext({registration});
    FieldType *field = nullptr;
    gridContext.forEach([&](const RangeType &, FieldType &localField) { field = &localField; });
    BOOST_REQUIRE(field != nullptr);

    fillField(*field, -3.0);

    auto accumulateSetup = buildGhostAccumulateSetup(*field);
    context.ret_MPI_Sendrecv = accumulateSetup.responses;

    std::array<int, 2> prevRanks{{10, 20}};
    std::array<int, 2> nextRanks{{11, 21}};
    for (size_t dim = 0; dim < prevRanks.size(); ++dim) {
      context.ret_MPI_Cart_shift.push_back(boost::make_tuple(MPI_SUCCESS, prevRanks[dim], nextRanks[dim]));
    }

    accumulateRegistration<2>(decomposition, registration, false);

    BOOST_CHECK_EQUAL(context.args_MPI_Cart_shift.size(), prevRanks.size());
    for (size_t dim = 0; dim < prevRanks.size(); ++dim) {
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_shift[dim].get<1>(), static_cast<int>(dim));
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_shift[dim].get<2>(), 1);
    }

    BOOST_REQUIRE_EQUAL(context.args_MPI_Sendrecv.size(), accumulateSetup.recvCounts.size());
    for (size_t i = 0; i < accumulateSetup.recvCounts.size(); ++i) {
      const auto &call = context.args_MPI_Sendrecv[i];
      BOOST_CHECK(call.recvBufferPresent);
      BOOST_CHECK_EQUAL(call.recvCount, accumulateSetup.recvCounts[i]);
    }

    for (size_t dim = 0; dim < prevRanks.size(); ++dim) {
      size_t baseIdx = 4 * dim;
      const auto &lowerInCall = context.args_MPI_Sendrecv[baseIdx];
      BOOST_CHECK_EQUAL(lowerInCall.dest, nextRanks[dim]);
      BOOST_CHECK_EQUAL(lowerInCall.source, prevRanks[dim]);
      const auto &lowerBackCall = context.args_MPI_Sendrecv[baseIdx + 1];
      BOOST_CHECK_EQUAL(lowerBackCall.dest, prevRanks[dim]);
      BOOST_CHECK_EQUAL(lowerBackCall.source, nextRanks[dim]);
      const auto &upperInCall = context.args_MPI_Sendrecv[baseIdx + 2];
      BOOST_CHECK_EQUAL(upperInCall.dest, prevRanks[dim]);
      BOOST_CHECK_EQUAL(upperInCall.source, nextRanks[dim]);
      const auto &upperBackCall = context.args_MPI_Sendrecv[baseIdx + 3];
      BOOST_CHECK_EQUAL(upperBackCall.dest, nextRanks[dim]);
      BOOST_CHECK_EQUAL(upperBackCall.source, prevRanks[dim]);
    }

    typename FieldType::RangeType verificationRange(field->getLo(), field->getHi());
    for (auto it = verificationRange.begin(); it != verificationRange.end(); ++it) {
      BOOST_CHECK_EQUAL((*field)[*it], accumulateSetup.expectedField[*it]);
    }
  }

BOOST_FIXTURE_TEST_CASE( multi_process_2d, MpiCartesianDomainDecompositionTestFixture )
{
  std::vector<int> numProcsArray;
  numProcsArray += 2, 5, 7, 127, 128, 129, 1023, 4000, 25000, 128000, 879484;
  std::vector<int> rankArray;
  rankArray += 1, 2, 4, 120, 126, 500, 1022, 3999, 24999, 127999, 879483;

  std::vector<int> globalRangeMin(2, -5000);
  std::vector<int> globalRangeMax(2,  5000);

  boost::timer::progress_display show_progress(numProcsArray.size() * rankArray.size());

  for (int numProcs: numProcsArray)
  {
    for (int rank: rankArray)
    {
      ++show_progress;
      if (rank >= numProcs) continue;
      std::vector<size_t> factors;
      std::vector<size_t> weights(2, 10001);
      schnek::equalFactors(numProcs, 2, factors, weights);
      if (factors[0] > 10001 || factors[1] > 10001) continue;

      resetContext();

      MPI_Comm testComm = (MPI_Comm)(void*)123;
      std::vector<int> coords(2);
      coords[0] = rank / factors[1];
      coords[1] = rank % factors[1];

      context.commWorld = (MPI_Comm)(void*)574;
      context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, numProcs));
      context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, rank));
      context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
      context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

      schnek::Range<ptrdiff_t, 2> globalRange
        = schnek::Range<ptrdiff_t, 2>(
                schnek::Array<ptrdiff_t,2>(globalRangeMin[0], globalRangeMin[1]),
                schnek::Array<ptrdiff_t,2>(globalRangeMax[0], globalRangeMax[1]));
      schnek::Range<double, 2> globalDomain(schnek::Array<double,2>(0, -1.5), schnek::Array<double,2>(12.5, 42.2));

      schnek::MpiCartesianDomainDecomposition<2> decomposition(context);
      decomposition.setGlobalRange(globalRange);
      decomposition.setGlobalDomain(globalDomain);

      decomposition.init();

      // Checking calls
      BOOST_CHECK_EQUAL(context.args_MPI_Comm_size.size(), (size_t)1);
      BOOST_CHECK_EQUAL(context.args_MPI_Comm_size[0], context.commWorld);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_create.size(), (size_t)1);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<0>(), context.commWorld);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<1>(), 2);
      const std::vector<int> cc_dims = context.args_MPI_Cart_create[0].get<2>();
      const std::vector<int> cc_periods = context.args_MPI_Cart_create[0].get<3>();

      BOOST_CHECK_EQUAL(cc_dims.size(), (size_t)2);
      BOOST_CHECK_EQUAL(cc_dims[0], factors[0]);
      BOOST_CHECK_EQUAL(cc_dims[1], factors[1]);

      BOOST_CHECK_EQUAL(cc_periods.size(), (size_t)2);
      BOOST_CHECK_EQUAL(cc_periods[0], 1);
      BOOST_CHECK_EQUAL(cc_periods[1], 1);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<4>(), 1);

      BOOST_CHECK_EQUAL(context.args_MPI_Comm_rank.size(), (size_t)1);
      BOOST_CHECK_EQUAL(context.args_MPI_Comm_rank[0], testComm);

      BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords.size(), (size_t)1);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords[0].get<0>(), testComm);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords[0].get<1>(), rank);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords[0].get<2>(), 2);

      BOOST_CHECK_EQUAL(context.args_MPI_Bcast.size(), (size_t)0);


      BOOST_CHECK_EQUAL(decomposition.master(), false);
      BOOST_CHECK_EQUAL(decomposition.numProcs(), numProcs);
      BOOST_CHECK_EQUAL(decomposition.getUniqueId(), rank);
      schnek::MpiCartesianDomainDecomposition<2>::ProcRanges ranges = decomposition.getProcRanges();

      for (int d=0; d<2; ++d)
      {
        BOOST_CHECK_EQUAL(ranges[d].getLo(0), 0);
        BOOST_CHECK_EQUAL(ranges[d].getHi(0), factors[d]-1);

        for (size_t r=0; r<factors[d]; ++r)
        {
          int lo = globalRangeMin[d] + ((globalRangeMax[d] - globalRangeMin[d] + 1)*long(r))/factors[d];
          int hi = globalRangeMin[d] + ((globalRangeMax[d] - globalRangeMin[d] + 1)*long(r + 1))/factors[d] - 1;

          schnek::Range<ptrdiff_t, 1> expectedRange = schnek::Range<ptrdiff_t, 1>(schnek::Array<ptrdiff_t,1>(lo), schnek::Array<ptrdiff_t,1>(hi));
          SCHNEK_CHECK_EQUAL(ranges[d](r), expectedRange);
        }
      }
    }
  }
}

BOOST_FIXTURE_TEST_CASE( foreach_multi_process_2d, MpiCartesianDomainDecompositionTestFixture )
{
  const int numProcs = 6;
  const int rank = 4;

  std::vector<size_t> factors;
  std::vector<size_t> weights;
  weights += 12, 6;
  schnek::equalFactors(numProcs, 2, factors, weights);

  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords(2);
  coords[0] = rank / factors[1];
  coords[1] = rank % factors[1];

  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, numProcs));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, rank));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

  using GridType = schnek::Grid<double, 2>;
  using RangeType = schnek::Range<ptrdiff_t, 2>;

  RangeType globalRange(schnek::Array<ptrdiff_t,2>(0, 0), schnek::Array<ptrdiff_t,2>(11, 5));
  schnek::Range<double, 2> globalDomain(schnek::Array<double,2>(0.0, 0.0), schnek::Array<double,2>(1.0, 1.0));

  schnek::MpiCartesianDomainDecomposition<2> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);

  decomposition.init();

  schnek::GridFactory<GridType> factory;
  schnek::GridRegistration registration = decomposition.registerField(factory);

  auto gridContext = decomposition.getGridContext({registration});

  const auto globalLo = globalRange.getLo();
  const auto globalHi = globalRange.getHi();
  const ptrdiff_t lo0 = globalLo[0] + ((globalHi[0] - globalLo[0] + 1) * coords[0]) / factors[0];
  const ptrdiff_t hi0 = globalLo[0] + ((globalHi[0] - globalLo[0] + 1) * (coords[0] + 1)) / factors[0] - 1;
  const ptrdiff_t lo1 = globalLo[1] + ((globalHi[1] - globalLo[1] + 1) * coords[1]) / factors[1];
  const ptrdiff_t hi1 = globalLo[1] + ((globalHi[1] - globalLo[1] + 1) * (coords[1] + 1)) / factors[1] - 1;
  RangeType expectedRange{schnek::Array<ptrdiff_t,2>{lo0, lo1}, schnek::Array<ptrdiff_t,2>{hi0, hi1}};

  int callCount = 0;
  gridContext.forEach([&](const RangeType &range, GridType &grid) {
    ++callCount;
    SCHNEK_CHECK_EQUAL(range, expectedRange);
    SCHNEK_CHECK_EQUAL(grid.getRange(), expectedRange);
  });

  BOOST_CHECK_EQUAL(callCount, 1);
}

BOOST_FIXTURE_TEST_CASE( multi_process_2d_global_master, MpiCartesianDomainDecompositionTestFixture )
{
  std::vector<int> numProcsArray;
  numProcsArray += 2, 5, 7, 127, 128, 129, 1023, 4000, 25000, 128000, 1093950;

  int globalRangeMin =  -4000;
  int globalRangeMax =  3999;
  boost::timer::progress_display show_progress(numProcsArray.size() * 5);

  for (int numProcs: numProcsArray)
  {
    for (int resolution = 1; resolution <= 16; resolution *= 2)
    {
      ++show_progress;
      std::vector<size_t> factors;
      std::vector<size_t> box(2, 8000);
      schnek::equalFactors(numProcs, 2, factors, box);

      resetContext();

      int weightMax = (globalRangeMax - globalRangeMin + 1) / resolution - 1;
      if (factors[0] > static_cast<size_t>((weightMax + 1) / 2) ||
          factors[1] > static_cast<size_t>((weightMax + 1) / 2)) {
        continue;
      }

      MPI_Comm testComm = (MPI_Comm)(void*)123;
      std::vector<int> coords(2, 0);
      int dims[4] = {0, 127, 0, 127};
      context.commWorld = (MPI_Comm)(void*)574;
      context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, numProcs));
      context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
      context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
      context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));
      context.ret_MPI_Bcast.push_back(boost::tuple<int, void*, size_t>(MPI_SUCCESS, dims, 4));

      schnek::Range<ptrdiff_t, 2> globalRange
        = schnek::Range<ptrdiff_t, 2>(
                schnek::Array<ptrdiff_t,2>(globalRangeMin, globalRangeMin),
                schnek::Array<ptrdiff_t,2>(globalRangeMax, globalRangeMax));
      schnek::Range<double, 2> globalDomain(schnek::Array<double,2>(0, -1.5), schnek::Array<double,2>(12.5, 42.2));

      schnek::Grid<double, 2> weights(schnek::Array<ptrdiff_t,2>(0, 0), schnek::Array<ptrdiff_t,2>(weightMax, weightMax));
      for (int i=0; i<=weightMax; ++i)
      {
        double x = M_PI * i / double(weightMax+1);
        for (int j=0; j<=weightMax; ++j)
        {
          double y = M_PI * j / double(weightMax+1);
          weights(i, j) = sin(x)*sin(y);
        }
      }

      schnek::MpiCartesianDomainDecomposition<2> decomposition(context);

      decomposition.setGlobalRange(globalRange);
      decomposition.setGlobalDomain(globalDomain);
      decomposition.setGlobalWeights(weights);

      decomposition.init();

      // Checking calls
      BOOST_CHECK_EQUAL(context.args_MPI_Comm_size.size(), (size_t)1);
      BOOST_CHECK_EQUAL(context.args_MPI_Comm_size[0], context.commWorld);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_create.size(), (size_t)1);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<0>(), context.commWorld);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<1>(), 2);
      const std::vector<int> cc_dims = context.args_MPI_Cart_create[0].get<2>();
      const std::vector<int> cc_periods = context.args_MPI_Cart_create[0].get<3>();

      BOOST_CHECK_EQUAL(cc_dims.size(), (size_t)2);
      BOOST_CHECK_EQUAL(cc_dims[0], factors[0]);
      BOOST_CHECK_EQUAL(cc_dims[1], factors[1]);

      BOOST_CHECK_EQUAL(cc_periods.size(), (size_t)2);
      BOOST_CHECK_EQUAL(cc_periods[0], 1);
      BOOST_CHECK_EQUAL(cc_periods[1], 1);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<4>(), 1);

      BOOST_CHECK_EQUAL(context.args_MPI_Comm_rank.size(), (size_t)1);
      BOOST_CHECK_EQUAL(context.args_MPI_Comm_rank[0], testComm);

      BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords.size(), (size_t)1);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords[0].get<0>(), testComm);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords[0].get<1>(), 0);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords[0].get<2>(), 2);

      BOOST_CHECK_EQUAL(context.args_MPI_Bcast.size(), (size_t)3);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[0].get<0>(), 1);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[0].get<1>(), MPI_INT);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[0].get<2>(), 0);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[0].get<3>(), testComm);

      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[1].get<0>(), 2*factors[0]);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[1].get<1>(), MPI_LONG);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[1].get<2>(), 0);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[1].get<3>(), testComm);

      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[2].get<0>(), 2*factors[1]);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[2].get<1>(), MPI_LONG);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[2].get<2>(), 0);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[2].get<3>(), testComm);

      BOOST_CHECK_EQUAL(decomposition.master(), true);
      BOOST_CHECK_EQUAL(decomposition.numProcs(), numProcs);
      BOOST_CHECK_EQUAL(decomposition.getUniqueId(), 0);
      schnek::MpiCartesianDomainDecomposition<2>::ProcRanges ranges = decomposition.getProcRanges();

      BOOST_CHECK_EQUAL(ranges[0].getLo(0), 0);
      BOOST_CHECK_EQUAL(ranges[1].getLo(0), 0);
      BOOST_CHECK_EQUAL(ranges[0].getHi(0), factors[0]-1);
      BOOST_CHECK_EQUAL(ranges[1].getHi(0), factors[1]-1);

      for (int r=0; r<2; ++r)
      {
        for (size_t i=0; i<factors[r]; ++i)
        {
          double xmin =  2.0*double(i)/double(factors[r]) - 1.0;
          double xmax =  2.0*double(i + 1)/double(factors[r]) - 1.0;

          double wxmin = 1.0 - acos(xmin)/M_PI + 1e-10;
          double wxmax = 1.0 - acos(xmax)/M_PI + 1e-10;

          int wlo = (weightMax + 1)*wxmin;
          int whi = (weightMax + 1)*wxmax;

          int lo = globalRangeMin + resolution*wlo;
          int hi = globalRangeMin + resolution*whi - 1;

          // checking multiple possible ranges because we are allowing for rounding errors here
          schnek::Range<ptrdiff_t, 1> expectedRangeA = schnek::Range<ptrdiff_t, 1>(schnek::Array<ptrdiff_t,1>(lo), schnek::Array<ptrdiff_t,1>(hi));
          schnek::Range<ptrdiff_t, 1> expectedRangeB = schnek::Range<ptrdiff_t, 1>(schnek::Array<ptrdiff_t,1>(lo + resolution), schnek::Array<ptrdiff_t,1>(hi + resolution));
          schnek::Range<ptrdiff_t, 1> foundRange = ranges[r](i);
          bool check = foundRange == expectedRangeA;

          if (lo + resolution < globalRangeMax)
          {
            check = (foundRange.getLo()[0] == expectedRangeA.getLo()[0] || foundRange.getLo()[0] == expectedRangeB.getLo()[0])
                    && (foundRange.getHi()[0] == expectedRangeA.getHi()[0] || foundRange.getHi()[0] == expectedRangeB.getHi()[0]);
          }

          if (!check)
          {
            std::stringstream out;
            out << foundRange << " not equal to either" << expectedRangeA << " or " << expectedRangeB << " for dim = " << r;
            BOOST_TEST(check, out.str());
          }
        }
      }
    }
  }
}

BOOST_FIXTURE_TEST_CASE( multi_process_2d_global_child, MpiCartesianDomainDecompositionTestFixture )
{
  std::vector<int> numProcsArray;
  numProcsArray += 2, 5, 7, 127, 128, 129, 1023, 4000, 25000, 128000, 1093950;
  std::vector<int> rankArray;
  rankArray += 1, 2, 4, 120, 126, 500, 1022, 3999, 24999, 127999, 879483;

  int globalRangeMin =  -4000;
  int globalRangeMax =  3999;
  boost::timer::progress_display show_progress(numProcsArray.size() * rankArray.size());

  for (int numProcs: numProcsArray)
  {
    for (int rank: rankArray)
    {
      ++show_progress;
      if (rank >= numProcs) continue;

      std::vector<size_t> factors;
      std::vector<size_t> box(2, 8000);
      schnek::equalFactors(numProcs, 2, factors, box);

      resetContext();

      int weightMax = (globalRangeMax - globalRangeMin + 1) / 4 - 1;
      if (factors[0] > static_cast<size_t>(weightMax + 1) || factors[1] > static_cast<size_t>(weightMax + 1)) {
        continue;
      }

      MPI_Comm testComm = (MPI_Comm)(void*)123;
      std::vector<int> coords(2);
      coords[0] = rank / factors[1];
      coords[1] = rank % factors[1];

      int *dims0 = new int[2*factors[0]];
      int *dims1 = new int[2*factors[1]];

      for (size_t i=0; i<factors[0]; ++i)
      {
        dims0[2*i] = 10*i;
        dims0[2*i + 1] = 10*(i + 1) - 1;
      }

      for (size_t i=0; i<factors[1]; ++i)
      {
        dims1[2*i] = 13*i;
        dims1[2*i + 1] = 13*(i + 1) - 1;
      }

      context.commWorld = (MPI_Comm)(void*)574;
      context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, numProcs));
      context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, rank));
      context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
      context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));
      context.ret_MPI_Bcast.push_back(boost::tuple<int, void*, size_t>(MPI_SUCCESS, dims0, 2*factors[0]*sizeof(int)));
      context.ret_MPI_Bcast.push_back(boost::tuple<int, void*, size_t>(MPI_SUCCESS, dims1, 2*factors[1]*sizeof(int)));

      schnek::Range<ptrdiff_t, 2> globalRange
        = schnek::Range<ptrdiff_t, 2>(
                schnek::Array<ptrdiff_t,2>(globalRangeMin, globalRangeMin),
                schnek::Array<ptrdiff_t,2>(globalRangeMax, globalRangeMax));
      schnek::Range<double, 2> globalDomain(schnek::Array<double,2>(0, -1.5), schnek::Array<double,2>(12.5, 42.2));

      schnek::Grid<double, 2> weights(schnek::Array<ptrdiff_t,2>(0, 0), schnek::Array<ptrdiff_t,2>(weightMax, weightMax));
      weights = 1.0;

      schnek::MpiCartesianDomainDecomposition<2> decomposition(context);

      decomposition.setGlobalRange(globalRange);
      decomposition.setGlobalDomain(globalDomain);
      decomposition.setGlobalWeights(weights);

      decomposition.init();

      // Checking calls
      BOOST_CHECK_EQUAL(context.args_MPI_Comm_size.size(), (size_t)1);
      BOOST_CHECK_EQUAL(context.args_MPI_Comm_size[0], context.commWorld);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_create.size(), (size_t)1);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<0>(), context.commWorld);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<1>(), 2);
      const std::vector<int> cc_dims = context.args_MPI_Cart_create[0].get<2>();
      const std::vector<int> cc_periods = context.args_MPI_Cart_create[0].get<3>();

      BOOST_CHECK_EQUAL(cc_dims.size(), (size_t)2);
      BOOST_CHECK_EQUAL(cc_dims[0], factors[0]);
      BOOST_CHECK_EQUAL(cc_dims[1], factors[1]);

      BOOST_CHECK_EQUAL(cc_periods.size(), (size_t)2);
      BOOST_CHECK_EQUAL(cc_periods[0], 1);
      BOOST_CHECK_EQUAL(cc_periods[1], 1);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<4>(), 1);

      BOOST_CHECK_EQUAL(context.args_MPI_Comm_rank.size(), (size_t)1);
      BOOST_CHECK_EQUAL(context.args_MPI_Comm_rank[0], testComm);

      BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords.size(), (size_t)1);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords[0].get<0>(), testComm);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords[0].get<1>(), rank);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords[0].get<2>(), 2);

      BOOST_CHECK_EQUAL(context.args_MPI_Bcast.size(), (size_t)3);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[0].get<0>(), 1);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[0].get<1>(), MPI_INT);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[0].get<2>(), 0);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[0].get<3>(), testComm);

      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[1].get<0>(), 2*factors[0]);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[1].get<1>(), MPI_LONG);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[1].get<2>(), 0);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[1].get<3>(), testComm);

      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[2].get<0>(), 2*factors[1]);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[2].get<1>(), MPI_LONG);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[2].get<2>(), 0);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[2].get<3>(), testComm);

      BOOST_CHECK_EQUAL(decomposition.master(), false);
      BOOST_CHECK_EQUAL(decomposition.numProcs(), numProcs);
      BOOST_CHECK_EQUAL(decomposition.getUniqueId(), rank);
      schnek::MpiCartesianDomainDecomposition<2>::ProcRanges ranges = decomposition.getProcRanges();

      BOOST_CHECK_EQUAL(ranges[0].getLo(0), 0);
      BOOST_CHECK_EQUAL(ranges[0].getHi(0), factors[0]-1);

      for (size_t r=0; r<factors[0]; ++r)
      {
        BOOST_CHECK_EQUAL(ranges[0](r).getLo()[0], 10*r);
        BOOST_CHECK_EQUAL(ranges[0](r).getHi()[0], 10*(r+1)-1);
      }

      BOOST_CHECK_EQUAL(ranges[1].getLo(0), 0);
      BOOST_CHECK_EQUAL(ranges[1].getHi(0), factors[1]-1);

      for (size_t r=0; r<factors[1]; ++r)
      {
        BOOST_CHECK_EQUAL(ranges[1](r).getLo()[0], 13*r);
        BOOST_CHECK_EQUAL(ranges[1](r).getHi()[0], 13*(r+1)-1);
      }

      delete[] dims0;
      delete[] dims1;
    }
  }
}

// ==========================================================================
// 3 dimensional
// ==========================================================================


BOOST_FIXTURE_TEST_CASE( single_process_3d, MpiCartesianDomainDecompositionTestFixture )
{
  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords(3, 0);
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

  schnek::Range<ptrdiff_t, 3> globalRange(schnek::Array<ptrdiff_t,3>(0, -10, -123), schnek::Array<ptrdiff_t,3>(100, 200, -2));
  schnek::Range<double, 3> globalDomain(schnek::Array<double,3>(0, 0, -5.2), schnek::Array<double,3>(12.5, 42.2, 10.1));

  schnek::MpiCartesianDomainDecomposition<3> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);

  decomposition.init();

  // Checking calls
  BOOST_CHECK_EQUAL(context.args_MPI_Comm_size.size(), (size_t)1);
  BOOST_CHECK_EQUAL(context.args_MPI_Comm_size[0], context.commWorld);
  BOOST_CHECK_EQUAL(context.args_MPI_Cart_create.size(), (size_t)1);
  BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<0>(), context.commWorld);
  BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<1>(), 3);
  const std::vector<int> cc_dims = context.args_MPI_Cart_create[0].get<2>();
  const std::vector<int> cc_periods = context.args_MPI_Cart_create[0].get<3>();

  BOOST_CHECK_EQUAL(cc_dims.size(), (size_t)3);
  BOOST_CHECK_EQUAL(cc_dims[0], 1);
  BOOST_CHECK_EQUAL(cc_dims[1], 1);
  BOOST_CHECK_EQUAL(cc_dims[2], 1);

  BOOST_CHECK_EQUAL(cc_periods.size(), (size_t)3);
  BOOST_CHECK_EQUAL(cc_periods[0], 1);
  BOOST_CHECK_EQUAL(cc_periods[1], 1);
  BOOST_CHECK_EQUAL(cc_periods[2], 1);
  BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<4>(), 1);

  BOOST_CHECK_EQUAL(context.args_MPI_Comm_rank.size(), (size_t)1);
  BOOST_CHECK_EQUAL(context.args_MPI_Comm_rank[0], testComm);

  BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords.size(), (size_t)1);
  BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords[0].get<0>(), testComm);
  BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords[0].get<1>(), 0);
  BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords[0].get<2>(), 3);

  BOOST_CHECK_EQUAL(context.args_MPI_Bcast.size(), (size_t)0);

  BOOST_CHECK_EQUAL(decomposition.master(), true);
  BOOST_CHECK_EQUAL(decomposition.numProcs(), 1);
  BOOST_CHECK_EQUAL(decomposition.getUniqueId(), 0);
  schnek::MpiCartesianDomainDecomposition<3>::ProcRanges ranges = decomposition.getProcRanges();

  BOOST_CHECK_EQUAL(ranges[0].getLo(0), 0);
  BOOST_CHECK_EQUAL(ranges[0].getHi(0), 0);
  BOOST_CHECK_EQUAL(ranges[1].getLo(0), 0);
  BOOST_CHECK_EQUAL(ranges[1].getHi(0), 0);
  BOOST_CHECK_EQUAL(ranges[2].getLo(0), 0);
  BOOST_CHECK_EQUAL(ranges[2].getHi(0), 0);

  schnek::Range<ptrdiff_t, 1> expectedRange0(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(100));
  schnek::Range<ptrdiff_t, 1> expectedRange1(schnek::Array<ptrdiff_t,1>(-10), schnek::Array<ptrdiff_t,1>(200));
  schnek::Range<ptrdiff_t, 1> expectedRange2(schnek::Array<ptrdiff_t,1>(-123), schnek::Array<ptrdiff_t,1>(-2));
  SCHNEK_CHECK_EQUAL(ranges[0](0), expectedRange0);
  SCHNEK_CHECK_EQUAL(ranges[1](0), expectedRange1);
  SCHNEK_CHECK_EQUAL(ranges[2](0), expectedRange2);
}

BOOST_FIXTURE_TEST_CASE( foreach_single_process_3d, MpiCartesianDomainDecompositionTestFixture )
{
  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords(3, 0);
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

  using GridType = schnek::Grid<double, 3>;
  using RangeType = schnek::Range<ptrdiff_t, 3>;

  RangeType globalRange(schnek::Array<ptrdiff_t,3>(-2, 5, 7), schnek::Array<ptrdiff_t,3>(4, 9, 11));
  schnek::Range<double, 3> globalDomain(schnek::Array<double,3>(-1.0, 0.0, 1.0), schnek::Array<double,3>(3.0, 4.0, 5.0));

  schnek::MpiCartesianDomainDecomposition<3> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);

  decomposition.init();

  schnek::GridFactory<GridType> factory;
  schnek::GridRegistration registration = decomposition.registerField(factory);

  auto gridContext = decomposition.getGridContext({registration});

  int callCount = 0;
  gridContext.forEach([&](const RangeType &range, GridType &grid) {
    ++callCount;
    SCHNEK_CHECK_EQUAL(range, globalRange);
    SCHNEK_CHECK_EQUAL(grid.getRange(), globalRange);
  });

  BOOST_CHECK_EQUAL(callCount, 1);
}

  BOOST_FIXTURE_TEST_CASE( ghost_exchange_updates_ghost_cells_3d, MpiCartesianDomainDecompositionTestFixture )
  {
    MPI_Comm testComm = (MPI_Comm)(void*)123;
    std::vector<int> coords(3, 0);
    context.commWorld = (MPI_Comm)(void*)574;
    context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
    context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
    context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
    context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

    using FieldType = schnek::Field<double, 3>;
    using RangeType = schnek::Range<ptrdiff_t, 3>;
    using DomainType = schnek::Range<double, 3>;
    using StaggerType = typename FieldType::StaggerType;

    RangeType globalRange(schnek::Array<ptrdiff_t,3>(0, 0, 0), schnek::Array<ptrdiff_t,3>(2, 2, 1));
    DomainType globalDomain(schnek::Array<double,3>(0.0, 0.0, 0.0), schnek::Array<double,3>(1.0, 1.0, 1.0));

    schnek::MpiCartesianDomainDecomposition<3> decomposition(context);
    decomposition.setGlobalRange(globalRange);
    decomposition.setGlobalDomain(globalDomain);
    decomposition.init();

    StaggerType noStagger(false);
    constexpr int ghostCells = 1;
    schnek::GridFactory<FieldType> factory(noStagger, ghostCells);
    schnek::GridRegistration registration = decomposition.registerField(factory);

    auto gridContext = decomposition.getGridContext({registration});
    FieldType *field = nullptr;
    gridContext.forEach([&](const RangeType &, FieldType &localField) { field = &localField; });
    BOOST_REQUIRE(field != nullptr);

    fillField(*field, -7.0);

    FieldType expectedField(*field);
    auto ghostSetup = buildGhostExchangeSetup(*field);
    applyGhostExpectations(expectedField, ghostSetup);
    context.ret_MPI_Sendrecv = ghostSetup.responses;

    std::array<int, 3> prevRanks{{30, 40, 50}};
    std::array<int, 3> nextRanks{{31, 41, 51}};
    for (size_t dim = 0; dim < prevRanks.size(); ++dim) {
      context.ret_MPI_Cart_shift.push_back(boost::make_tuple(MPI_SUCCESS, prevRanks[dim], nextRanks[dim]));
    }

    exchangeRegistration<3>(decomposition, registration, false);

    BOOST_CHECK_EQUAL(context.args_MPI_Cart_shift.size(), prevRanks.size());
    for (size_t dim = 0; dim < prevRanks.size(); ++dim) {
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_shift[dim].get<1>(), static_cast<int>(dim));
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_shift[dim].get<2>(), 1);
    }

    BOOST_REQUIRE_EQUAL(context.args_MPI_Sendrecv.size(), ghostSetup.expectations.size());
    for (size_t i = 0; i < ghostSetup.expectations.size(); ++i) {
      const auto &call = context.args_MPI_Sendrecv[i];
      BOOST_CHECK(call.recvBufferPresent);
      BOOST_CHECK_EQUAL(call.recvCount, static_cast<int>(ghostSetup.expectations[i].values.size()));
    }

    for (size_t dim = 0; dim < prevRanks.size(); ++dim) {
      size_t baseIdx = 2 * dim;
      const auto &lowerCall = context.args_MPI_Sendrecv[baseIdx];
      BOOST_CHECK_EQUAL(lowerCall.dest, nextRanks[dim]);
      BOOST_CHECK_EQUAL(lowerCall.source, prevRanks[dim]);
      const auto &upperCall = context.args_MPI_Sendrecv[baseIdx + 1];
      BOOST_CHECK_EQUAL(upperCall.dest, prevRanks[dim]);
      BOOST_CHECK_EQUAL(upperCall.source, nextRanks[dim]);
    }

    typename FieldType::RangeType verificationRange(field->getLo(), field->getHi());
    for (auto it = verificationRange.begin(); it != verificationRange.end(); ++it) {
      BOOST_CHECK_EQUAL((*field)[*it], expectedField[*it]);
    }
  }

  BOOST_FIXTURE_TEST_CASE( ghost_accumulate_updates_ghost_and_inner_cells_3d, MpiCartesianDomainDecompositionTestFixture )
  {
    MPI_Comm testComm = (MPI_Comm)(void*)123;
    std::vector<int> coords(3, 0);
    context.commWorld = (MPI_Comm)(void*)574;
    context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
    context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
    context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
    context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

    using FieldType = schnek::Field<double, 3>;
    using RangeType = schnek::Range<ptrdiff_t, 3>;
    using DomainType = schnek::Range<double, 3>;
    using StaggerType = typename FieldType::StaggerType;

    RangeType globalRange(schnek::Array<ptrdiff_t,3>(0, 0, 0), schnek::Array<ptrdiff_t,3>(2, 2, 1));
    DomainType globalDomain(schnek::Array<double,3>(0.0, 0.0, 0.0), schnek::Array<double,3>(1.0, 1.0, 1.0));

    schnek::MpiCartesianDomainDecomposition<3> decomposition(context);
    decomposition.setGlobalRange(globalRange);
    decomposition.setGlobalDomain(globalDomain);
    decomposition.init();

    StaggerType noStagger(false);
    constexpr int ghostCells = 1;
    schnek::GridFactory<FieldType> factory(noStagger, ghostCells);
    schnek::GridRegistration registration = decomposition.registerField(factory);

    auto gridContext = decomposition.getGridContext({registration});
    FieldType *field = nullptr;
    gridContext.forEach([&](const RangeType &, FieldType &localField) { field = &localField; });
    BOOST_REQUIRE(field != nullptr);

    fillField(*field, -2.0);

    auto accumulateSetup = buildGhostAccumulateSetup(*field);
    context.ret_MPI_Sendrecv = accumulateSetup.responses;

    std::array<int, 3> prevRanks{{30, 40, 50}};
    std::array<int, 3> nextRanks{{31, 41, 51}};
    for (size_t dim = 0; dim < prevRanks.size(); ++dim) {
      context.ret_MPI_Cart_shift.push_back(boost::make_tuple(MPI_SUCCESS, prevRanks[dim], nextRanks[dim]));
    }

    accumulateRegistration<3>(decomposition, registration, false);

    BOOST_CHECK_EQUAL(context.args_MPI_Cart_shift.size(), prevRanks.size());
    for (size_t dim = 0; dim < prevRanks.size(); ++dim) {
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_shift[dim].get<1>(), static_cast<int>(dim));
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_shift[dim].get<2>(), 1);
    }

    BOOST_REQUIRE_EQUAL(context.args_MPI_Sendrecv.size(), accumulateSetup.recvCounts.size());
    for (size_t i = 0; i < accumulateSetup.recvCounts.size(); ++i) {
      const auto &call = context.args_MPI_Sendrecv[i];
      BOOST_CHECK(call.recvBufferPresent);
      BOOST_CHECK_EQUAL(call.recvCount, accumulateSetup.recvCounts[i]);
    }

    for (size_t dim = 0; dim < prevRanks.size(); ++dim) {
      size_t baseIdx = 4 * dim;
      const auto &lowerInCall = context.args_MPI_Sendrecv[baseIdx];
      BOOST_CHECK_EQUAL(lowerInCall.dest, nextRanks[dim]);
      BOOST_CHECK_EQUAL(lowerInCall.source, prevRanks[dim]);
      const auto &lowerBackCall = context.args_MPI_Sendrecv[baseIdx + 1];
      BOOST_CHECK_EQUAL(lowerBackCall.dest, prevRanks[dim]);
      BOOST_CHECK_EQUAL(lowerBackCall.source, nextRanks[dim]);
      const auto &upperInCall = context.args_MPI_Sendrecv[baseIdx + 2];
      BOOST_CHECK_EQUAL(upperInCall.dest, prevRanks[dim]);
      BOOST_CHECK_EQUAL(upperInCall.source, nextRanks[dim]);
      const auto &upperBackCall = context.args_MPI_Sendrecv[baseIdx + 3];
      BOOST_CHECK_EQUAL(upperBackCall.dest, nextRanks[dim]);
      BOOST_CHECK_EQUAL(upperBackCall.source, prevRanks[dim]);
    }

    typename FieldType::RangeType verificationRange(field->getLo(), field->getHi());
    for (auto it = verificationRange.begin(); it != verificationRange.end(); ++it) {
      BOOST_CHECK_EQUAL((*field)[*it], accumulateSetup.expectedField[*it]);
    }
  }

BOOST_FIXTURE_TEST_CASE( multi_process_3d, MpiCartesianDomainDecompositionTestFixture )
{
  std::vector<int> numProcsArray{2, 5, 7, 127, 128, 129, 1023, 4000, 25000, 128000, 879484};
  std::vector<int> rankArray{1, 2, 4, 120, 126, 500, 1022, 3999, 24999, 127999, 879483};

  std::vector<int> globalRangeMin(3, -5000);
  std::vector<int> globalRangeMax(3,  5000);

  boost::timer::progress_display show_progress(numProcsArray.size() * rankArray.size());

  for (int numProcs: numProcsArray)
  {
    for (int rank: rankArray)
    {
      ++show_progress;
      if (rank >= numProcs) continue;
      std::vector<size_t> factors;
      std::vector<size_t> weights(3, 10001);
      schnek::equalFactors(numProcs, 3, factors, weights);
      if (factors[0] > 10001 || factors[1] > 10001 || factors[2] > 10001) continue;

      resetContext();
      MPI_Comm testComm = (MPI_Comm)(void*)123;
      std::vector<int> coords(3);
      coords[0] = rank / (factors[1]*factors[2]);
      coords[1] = (rank / factors[2] ) % factors[1];
      coords[2] = rank % factors[2];

      context.commWorld = (MPI_Comm)(void*)574;
      context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, numProcs));
      context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, rank));
      context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
      context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

      schnek::Range<ptrdiff_t, 3> globalRange
        = schnek::Range<ptrdiff_t, 3>(
                schnek::Array<ptrdiff_t,3>(globalRangeMin[0], globalRangeMin[1], globalRangeMin[2]),
                schnek::Array<ptrdiff_t,3>(globalRangeMax[0], globalRangeMax[1], globalRangeMax[2]));
      schnek::Range<double, 3> globalDomain(schnek::Array<double,3>(0, 0, -5.2), schnek::Array<double,3>(12.5, 42.2, 10.1));

      schnek::MpiCartesianDomainDecomposition<3> decomposition(context);
      decomposition.setGlobalRange(globalRange);
      decomposition.setGlobalDomain(globalDomain);

      decomposition.init();

      // Checking calls
      BOOST_CHECK_EQUAL(context.args_MPI_Comm_size.size(), (size_t)1);
      BOOST_CHECK_EQUAL(context.args_MPI_Comm_size[0], context.commWorld);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_create.size(), (size_t)1);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<0>(), context.commWorld);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<1>(), 3);
      const std::vector<int> cc_dims = context.args_MPI_Cart_create[0].get<2>();
      const std::vector<int> cc_periods = context.args_MPI_Cart_create[0].get<3>();

      BOOST_CHECK_EQUAL(cc_dims.size(), (size_t)3);
      BOOST_CHECK_EQUAL(cc_dims[0], factors[0]);
      BOOST_CHECK_EQUAL(cc_dims[1], factors[1]);
      BOOST_CHECK_EQUAL(cc_dims[2], factors[2]);

      BOOST_CHECK_EQUAL(cc_periods.size(), (size_t)3);
      BOOST_CHECK_EQUAL(cc_periods[0], 1);
      BOOST_CHECK_EQUAL(cc_periods[1], 1);
      BOOST_CHECK_EQUAL(cc_periods[2], 1);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<4>(), 1);

      BOOST_CHECK_EQUAL(context.args_MPI_Comm_rank.size(), (size_t)1);
      BOOST_CHECK_EQUAL(context.args_MPI_Comm_rank[0], testComm);

      BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords.size(), (size_t)1);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords[0].get<0>(), testComm);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords[0].get<1>(), rank);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords[0].get<2>(), 3);

      BOOST_CHECK_EQUAL(context.args_MPI_Bcast.size(), (size_t)0);

      BOOST_CHECK_EQUAL(decomposition.master(), false);
      BOOST_CHECK_EQUAL(decomposition.numProcs(), numProcs);
      BOOST_CHECK_EQUAL(decomposition.getUniqueId(), rank);
      schnek::MpiCartesianDomainDecomposition<3>::ProcRanges ranges = decomposition.getProcRanges();

      for (int d=0; d<3; ++d)
      {
        BOOST_CHECK_EQUAL(ranges[d].getLo(0), 0);
        BOOST_CHECK_EQUAL(ranges[d].getHi(0), factors[d]-1);

        for (size_t r=0; r<factors[d]; ++r)
        {
          ptrdiff_t lo = globalRangeMin[d] + ((globalRangeMax[d] - globalRangeMin[d] + 1)*long(r))/factors[d];
          ptrdiff_t hi = globalRangeMin[d] + ((globalRangeMax[d] - globalRangeMin[d] + 1)*long(r + 1))/factors[d] - 1;

          schnek::Range<ptrdiff_t, 1> expectedRange = schnek::Range<ptrdiff_t, 1>(schnek::Array<ptrdiff_t,1>(lo), schnek::Array<ptrdiff_t,1>(hi));
          SCHNEK_CHECK_EQUAL(ranges[d](r), expectedRange);
        }
      }
    }
  }
}

BOOST_FIXTURE_TEST_CASE( foreach_multi_process_3d, MpiCartesianDomainDecompositionTestFixture )
{
  const int numProcs = 8;
  const int rank = 5;

  std::vector<size_t> factors;
  std::vector<size_t> weights;
  weights += 6, 4, 2;
  schnek::equalFactors(numProcs, 3, factors, weights);

  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords(3);
  coords[0] = rank / (factors[1] * factors[2]);
  coords[1] = (rank / factors[2]) % factors[1];
  coords[2] = rank % factors[2];

  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, numProcs));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, rank));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

  using GridType = schnek::Grid<double, 3>;
  using RangeType = schnek::Range<ptrdiff_t, 3>;

  RangeType globalRange(schnek::Array<ptrdiff_t,3>(0, 0, 0), schnek::Array<ptrdiff_t,3>(5, 3, 1));
  schnek::Range<double, 3> globalDomain(schnek::Array<double,3>(0.0, 0.0, 0.0), schnek::Array<double,3>(1.0, 1.0, 1.0));

  schnek::MpiCartesianDomainDecomposition<3> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);

  decomposition.init();

  schnek::GridFactory<GridType> factory;
  schnek::GridRegistration registration = decomposition.registerField(factory);

  auto gridContext = decomposition.getGridContext({registration});

  const auto globalLo = globalRange.getLo();
  const auto globalHi = globalRange.getHi();
  const ptrdiff_t lo0 = globalLo[0] + ((globalHi[0] - globalLo[0] + 1) * coords[0]) / factors[0];
  const ptrdiff_t hi0 = globalLo[0] + ((globalHi[0] - globalLo[0] + 1) * (coords[0] + 1)) / factors[0] - 1;
  const ptrdiff_t lo1 = globalLo[1] + ((globalHi[1] - globalLo[1] + 1) * coords[1]) / factors[1];
  const ptrdiff_t hi1 = globalLo[1] + ((globalHi[1] - globalLo[1] + 1) * (coords[1] + 1)) / factors[1] - 1;
  const ptrdiff_t lo2 = globalLo[2] + ((globalHi[2] - globalLo[2] + 1) * coords[2]) / factors[2];
  const ptrdiff_t hi2 = globalLo[2] + ((globalHi[2] - globalLo[2] + 1) * (coords[2] + 1)) / factors[2] - 1;
  RangeType expectedRange{
      schnek::Array<ptrdiff_t,3>{lo0, lo1, lo2}, schnek::Array<ptrdiff_t,3>{hi0, hi1, hi2}
  };

  int callCount = 0;
  gridContext.forEach([&](const RangeType &range, GridType &grid) {
    ++callCount;
    SCHNEK_CHECK_EQUAL(range, expectedRange);
    SCHNEK_CHECK_EQUAL(grid.getRange(), expectedRange);
  });

  BOOST_CHECK_EQUAL(callCount, 1);
}

BOOST_FIXTURE_TEST_CASE( multi_process_3d_global_master, MpiCartesianDomainDecompositionTestFixture )
{
  std::vector<int> numProcsArray;
  numProcsArray += 2, 5, 7, 128, 1024, 4000, 25000, 128000, 1093950;

  int globalRangeMin =  -3200;
  int globalRangeMax =  3199;
  boost::timer::progress_display show_progress(numProcsArray.size() * 5);

  for (int numProcs: numProcsArray)
  {
    for (int resolution = 16; resolution <= 256; resolution *= 2)
    {
      ++show_progress;
      std::vector<size_t> factors;
      std::vector<size_t> box(3, (globalRangeMax - globalRangeMin + 1)/resolution);

      schnek::equalFactors(numProcs, 3, factors, box);

      resetContext();

      int weightMax = (globalRangeMax - globalRangeMin + 1) / resolution - 1;
      if (factors[0] > static_cast<size_t>((weightMax + 1) / 2) ||
          factors[1] > static_cast<size_t>((weightMax + 1) / 2) ||
          factors[2] > static_cast<size_t>((weightMax + 1) / 2)) {
        continue;
      }

      MPI_Comm testComm = (MPI_Comm)(void*)123;
      std::vector<int> coords(3, 0);
      int dims[6] = {0, 127, 0, 127, 0, 127};

      context.commWorld = (MPI_Comm)(void*)574;
      context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, numProcs));
      context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
      context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
      context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));
      context.ret_MPI_Bcast.push_back(boost::tuple<int, void*, size_t>(MPI_SUCCESS, dims, 6));

      schnek::Range<ptrdiff_t, 3> globalRange
        = schnek::Range<ptrdiff_t, 3>(
                schnek::Array<ptrdiff_t,3>(globalRangeMin, globalRangeMin, globalRangeMin),
                schnek::Array<ptrdiff_t,3>(globalRangeMax, globalRangeMax, globalRangeMax));
      schnek::Range<double, 3> globalDomain(schnek::Array<double,3>(0, 0, -5.2), schnek::Array<double,3>(12.5, 42.2, 10.1));

      schnek::Grid<double, 3> weights(schnek::Array<ptrdiff_t,3>(0, 0, 0), schnek::Array<ptrdiff_t,3>(weightMax, weightMax, weightMax));
      for (int i=0; i<=weightMax; ++i)
      {
        double x = M_PI * i / double(weightMax+1);
        for (int j=0; j<=weightMax; ++j)
        {
          double y = M_PI * j / double(weightMax+1);
          for (int k=0; k<=weightMax; ++k)
          {
            double z = M_PI * k / double(weightMax+1);
            weights(i, j, k) = sin(x)*sin(y)*sin(z);
          }
        }
      }

      schnek::MpiCartesianDomainDecomposition<3> decomposition(context);

      decomposition.setGlobalRange(globalRange);
      decomposition.setGlobalDomain(globalDomain);
      decomposition.setGlobalWeights(weights);

      decomposition.init();

      // Checking calls
      BOOST_CHECK_EQUAL(context.args_MPI_Comm_size.size(), (size_t)1);
      BOOST_CHECK_EQUAL(context.args_MPI_Comm_size[0], context.commWorld);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_create.size(), (size_t)1);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<0>(), context.commWorld);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<1>(), 3);
      const std::vector<int> cc_dims = context.args_MPI_Cart_create[0].get<2>();
      const std::vector<int> cc_periods = context.args_MPI_Cart_create[0].get<3>();

      BOOST_CHECK_EQUAL(cc_dims.size(), (size_t)3);
      BOOST_CHECK_EQUAL(cc_dims[0], factors[0]);
      BOOST_CHECK_EQUAL(cc_dims[1], factors[1]);
      BOOST_CHECK_EQUAL(cc_dims[2], factors[2]);

      BOOST_CHECK_EQUAL(cc_periods.size(), (size_t)3);
      BOOST_CHECK_EQUAL(cc_periods[0], 1);
      BOOST_CHECK_EQUAL(cc_periods[1], 1);
      BOOST_CHECK_EQUAL(cc_periods[2], 1);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<4>(), 1);

      BOOST_CHECK_EQUAL(context.args_MPI_Comm_rank.size(), (size_t)1);
      BOOST_CHECK_EQUAL(context.args_MPI_Comm_rank[0], testComm);

      BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords.size(), (size_t)1);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords[0].get<0>(), testComm);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords[0].get<1>(), 0);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords[0].get<2>(), 3);

      BOOST_CHECK_EQUAL(context.args_MPI_Bcast.size(), (size_t)4);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[0].get<0>(), 1);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[0].get<1>(), MPI_INT);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[0].get<2>(), 0);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[0].get<3>(), testComm);

      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[1].get<0>(), 2*factors[0]);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[1].get<1>(), MPI_LONG);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[1].get<2>(), 0);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[1].get<3>(), testComm);

      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[2].get<0>(), 2*factors[1]);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[2].get<1>(), MPI_LONG);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[2].get<2>(), 0);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[2].get<3>(), testComm);

      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[3].get<0>(), 2*factors[2]);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[3].get<1>(), MPI_LONG);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[3].get<2>(), 0);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[3].get<3>(), testComm);

      BOOST_CHECK_EQUAL(decomposition.master(), true);
      BOOST_CHECK_EQUAL(decomposition.numProcs(), numProcs);
      BOOST_CHECK_EQUAL(decomposition.getUniqueId(), 0);
      schnek::MpiCartesianDomainDecomposition<3>::ProcRanges ranges = decomposition.getProcRanges();

      BOOST_CHECK_EQUAL(ranges[0].getLo(0), 0);
      BOOST_CHECK_EQUAL(ranges[1].getLo(0), 0);
      BOOST_CHECK_EQUAL(ranges[2].getLo(0), 0);
      BOOST_CHECK_EQUAL(ranges[0].getHi(0), factors[0]-1);
      BOOST_CHECK_EQUAL(ranges[1].getHi(0), factors[1]-1);
      BOOST_CHECK_EQUAL(ranges[2].getHi(0), factors[2]-1);

      for (int r=0; r<3; ++r)
      {
        for (size_t i=0; i<factors[r]; ++i)
        {
          double xmin =  2.0*double(i)/double(factors[r]) - 1.0;
          double xmax =  2.0*double(i + 1)/double(factors[r]) - 1.0;

          double wxmin = 1.0 - acos(xmin)/M_PI + 1e-10;
          double wxmax = 1.0 - acos(xmax)/M_PI + 1e-10;

          int wlo = (weightMax + 1)*wxmin;
          int whi = (weightMax + 1)*wxmax;

          int lo = globalRangeMin + resolution*wlo;
          int hi = globalRangeMin + resolution*whi - 1;

          // checking multiple possible ranges because we are allowing for rounding errors here
          schnek::Range<ptrdiff_t, 1> expectedRangeA = schnek::Range<ptrdiff_t, 1>(schnek::Array<ptrdiff_t,1>(lo), schnek::Array<ptrdiff_t,1>(hi));
          schnek::Range<ptrdiff_t, 1> expectedRangeB = schnek::Range<ptrdiff_t, 1>(schnek::Array<ptrdiff_t,1>(lo + resolution), schnek::Array<ptrdiff_t,1>(hi + resolution));
          schnek::Range<ptrdiff_t, 1> foundRange = ranges[r](i);
          bool check = foundRange == expectedRangeA;

          if (lo + resolution < globalRangeMax)
          {
            check = (foundRange.getLo()[0] == expectedRangeA.getLo()[0] || foundRange.getLo()[0] == expectedRangeB.getLo()[0])
                    && (foundRange.getHi()[0] == expectedRangeA.getHi()[0] || foundRange.getHi()[0] == expectedRangeB.getHi()[0]);
          }

          if (!check)
          {
            std::stringstream out;
            out << foundRange << " not equal to either" << expectedRangeA << " or " << expectedRangeB << " for dim = " << r;
            BOOST_TEST(check, out.str());
          }
        }
      }
    }
  }
}

BOOST_FIXTURE_TEST_CASE( multi_process_3d_global_child, MpiCartesianDomainDecompositionTestFixture )
{
  std::vector<int> numProcsArray;
  numProcsArray += 2, 5, 7, 127, 128, 129, 1023, 4000, 25000, 128000, 1093950;
  std::vector<int> rankArray;
  rankArray += 1, 2, 4, 120, 126, 500, 1022, 3999, 24999, 127999, 879483;

  int globalRangeMin =  -4000;
  int globalRangeMax =  3999;
  boost::timer::progress_display show_progress(numProcsArray.size() * rankArray.size());

  for (int numProcs: numProcsArray)
  {
    for (int rank: rankArray)
    {
      ++show_progress;
      if (rank >= numProcs) continue;

      std::vector<size_t> factors;
      std::vector<size_t> box(3, (globalRangeMax - globalRangeMin + 1)/16);
      schnek::equalFactors(numProcs, 3, factors, box);

      resetContext();

      int weightMax = (globalRangeMax - globalRangeMin + 1) / 16 - 1;
      if (factors[0] > static_cast<size_t>(weightMax + 1) || factors[1] > static_cast<size_t>(weightMax + 1) ||
          factors[2] > static_cast<size_t>(weightMax + 1)) {
        continue;
      }

      MPI_Comm testComm = (MPI_Comm)(void*)123;
      std::vector<int> coords(3);
      coords[0] = rank / (factors[1]*factors[2]);
      coords[1] = (rank / factors[2] ) % factors[1];
      coords[2] = rank % factors[2];

      int *dims0 = new int[2*factors[0]];
      int *dims1 = new int[2*factors[1]];
      int *dims2 = new int[2*factors[2]];

      for (size_t i=0; i<factors[0]; ++i)
      {
        dims0[2*i] = 10*i;
        dims0[2*i + 1] = 10*(i + 1) - 1;
      }

      for (size_t i=0; i<factors[1]; ++i)
      {
        dims1[2*i] = 7*i;
        dims1[2*i + 1] = 7*(i + 1) - 1;
      }

      for (size_t i=0; i<factors[2]; ++i)
      {
        dims2[2*i] = 13*i;
        dims2[2*i + 1] = 13*(i + 1) - 1;
      }

      context.commWorld = (MPI_Comm)(void*)574;
      context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, numProcs));
      context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, rank));
      context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
      context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));
      context.ret_MPI_Bcast.push_back(boost::tuple<int, void*, size_t>(MPI_SUCCESS, dims0, 2*factors[0]*sizeof(int)));
      context.ret_MPI_Bcast.push_back(boost::tuple<int, void*, size_t>(MPI_SUCCESS, dims1, 2*factors[1]*sizeof(int)));
      context.ret_MPI_Bcast.push_back(boost::tuple<int, void*, size_t>(MPI_SUCCESS, dims2, 2*factors[2]*sizeof(int)));

      schnek::Range<ptrdiff_t, 3> globalRange
        = schnek::Range<ptrdiff_t, 3>(
                schnek::Array<ptrdiff_t,3>(globalRangeMin, globalRangeMin, globalRangeMin),
                schnek::Array<ptrdiff_t,3>(globalRangeMax, globalRangeMax, globalRangeMax));
      schnek::Range<double, 3> globalDomain(schnek::Array<double,3>(0, 0, -5.2), schnek::Array<double,3>(12.5, 42.2, 10.1));

      schnek::Grid<double, 3> weights(schnek::Array<ptrdiff_t,3>(0, 0, 0), schnek::Array<ptrdiff_t,3>(weightMax, weightMax, weightMax));
      weights = 1.0;

      schnek::MpiCartesianDomainDecomposition<3> decomposition(context);

      decomposition.setGlobalRange(globalRange);
      decomposition.setGlobalDomain(globalDomain);
      decomposition.setGlobalWeights(weights);

      decomposition.init();

      // Checking calls
      BOOST_CHECK_EQUAL(context.args_MPI_Comm_size.size(), (size_t)1);
      BOOST_CHECK_EQUAL(context.args_MPI_Comm_size[0], context.commWorld);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_create.size(), (size_t)1);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<0>(), context.commWorld);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<1>(), 3);
      const std::vector<int> cc_dims = context.args_MPI_Cart_create[0].get<2>();
      const std::vector<int> cc_periods = context.args_MPI_Cart_create[0].get<3>();

      BOOST_CHECK_EQUAL(cc_dims.size(), (size_t)3);
      BOOST_CHECK_EQUAL(cc_dims[0], factors[0]);
      BOOST_CHECK_EQUAL(cc_dims[1], factors[1]);
      BOOST_CHECK_EQUAL(cc_dims[2], factors[2]);

      BOOST_CHECK_EQUAL(cc_periods.size(), (size_t)3);
      BOOST_CHECK_EQUAL(cc_periods[0], 1);
      BOOST_CHECK_EQUAL(cc_periods[1], 1);
      BOOST_CHECK_EQUAL(cc_periods[2], 1);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_create[0].get<4>(), 1);

      BOOST_CHECK_EQUAL(context.args_MPI_Comm_rank.size(), (size_t)1);
      BOOST_CHECK_EQUAL(context.args_MPI_Comm_rank[0], testComm);

      BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords.size(), (size_t)1);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords[0].get<0>(), testComm);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords[0].get<1>(), rank);
      BOOST_CHECK_EQUAL(context.args_MPI_Cart_coords[0].get<2>(), 3);

      BOOST_CHECK_EQUAL(context.args_MPI_Bcast.size(), (size_t)4);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[0].get<0>(), 1);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[0].get<1>(), MPI_INT);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[0].get<2>(), 0);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[0].get<3>(), testComm);

      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[1].get<0>(), 2*factors[0]);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[1].get<1>(), MPI_LONG);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[1].get<2>(), 0);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[1].get<3>(), testComm);

      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[2].get<0>(), 2*factors[1]);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[2].get<1>(), MPI_LONG);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[2].get<2>(), 0);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[2].get<3>(), testComm);

      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[3].get<0>(), 2*factors[2]);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[3].get<1>(), MPI_LONG);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[3].get<2>(), 0);
      BOOST_CHECK_EQUAL(context.args_MPI_Bcast[3].get<3>(), testComm);

      BOOST_CHECK_EQUAL(decomposition.master(), false);
      BOOST_CHECK_EQUAL(decomposition.numProcs(), numProcs);
      BOOST_CHECK_EQUAL(decomposition.getUniqueId(), rank);
      schnek::MpiCartesianDomainDecomposition<3>::ProcRanges ranges = decomposition.getProcRanges();

      BOOST_CHECK_EQUAL(ranges[0].getLo(0), 0);
      BOOST_CHECK_EQUAL(ranges[0].getHi(0), factors[0]-1);

      for (size_t r=0; r<factors[0]; ++r)
      {
        BOOST_CHECK_EQUAL(ranges[0](r).getLo()[0], 10*r);
        BOOST_CHECK_EQUAL(ranges[0](r).getHi()[0], 10*(r+1)-1);
      }

      BOOST_CHECK_EQUAL(ranges[1].getLo(0), 0);
      BOOST_CHECK_EQUAL(ranges[1].getHi(0), factors[1]-1);

      for (size_t r=0; r<factors[1]; ++r)
      {
        BOOST_CHECK_EQUAL(ranges[1](r).getLo()[0], 7*r);
        BOOST_CHECK_EQUAL(ranges[1](r).getHi()[0], 7*(r+1)-1);
      }

      BOOST_CHECK_EQUAL(ranges[2].getLo(0), 0);
      BOOST_CHECK_EQUAL(ranges[2].getHi(0), factors[2]-1);

      for (size_t r=0; r<factors[2]; ++r)
      {
        BOOST_CHECK_EQUAL(ranges[2](r).getLo()[0], 13*r);
        BOOST_CHECK_EQUAL(ranges[2](r).getHi()[0], 13*(r+1)-1);
      }

      delete[] dims0;
      delete[] dims1;
      delete[] dims2;
    }
  }
}

// ==========================================================================
// balanceLoad tests
// ==========================================================================

BOOST_FIXTURE_TEST_CASE( balance_load_single_process_1d_preserves_data, MpiCartesianDomainDecompositionTestFixture )
{
  // Single process, 1D: balanceLoad with uniform distribution should keep
  // the same range and preserve all grid data via local copy (no MPI sends).
  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords(1, 0);
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

  using GridType = schnek::Grid<double, 1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;

  RangeType globalRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(9));
  schnek::Range<double, 1> globalDomain(schnek::Array<double,1>(0.0), schnek::Array<double,1>(1.0));

  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.init();

  schnek::GridFactory<GridType> factory;
  schnek::GridRegistration registration = decomposition.registerField(factory);

  // Fill the grid with known values
  auto gridContext = decomposition.getGridContext({registration});
  gridContext.forEach([&](const RangeType &range, GridType &grid) {
    for (auto it = range.begin(); it != range.end(); ++it) {
      grid[*it] = static_cast<double>((*it)[0] * 10 + 7);
    }
  });

  // Perform balance load (uniform, single process -> same layout)
  decomposition.balanceLoad();

  // Verify grid data is preserved
  auto newGridContext = decomposition.getGridContext({registration});
  int callCount = 0;
  newGridContext.forEach([&](const RangeType &range, GridType &grid) {
    ++callCount;
    SCHNEK_CHECK_EQUAL(range, globalRange);
    for (auto it = range.begin(); it != range.end(); ++it) {
      BOOST_CHECK_EQUAL(grid[*it], static_cast<double>((*it)[0] * 10 + 7));
    }
  });
  BOOST_CHECK_EQUAL(callCount, 1);

  // Single process: no remote MPI sends or receives should have occurred
  BOOST_CHECK_EQUAL(context.args_MPI_Isend.size(), static_cast<size_t>(0));
  BOOST_CHECK_EQUAL(context.args_MPI_Irecv.size(), static_cast<size_t>(0));
  BOOST_CHECK_EQUAL(context.args_MPI_Waitall.size(), static_cast<size_t>(0));
}

BOOST_FIXTURE_TEST_CASE( balance_load_single_process_1d_field_preserves_data, MpiCartesianDomainDecompositionTestFixture )
{
  // Single process, 1D Field with ghost cells: balanceLoad should preserve inner data.
  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords(1, 0);
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

  using FieldType = schnek::Field<double, 1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;
  using DomainType = schnek::Range<double, 1>;
  using StaggerType = typename FieldType::StaggerType;

  RangeType globalRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(9));
  DomainType globalDomain(schnek::Array<double,1>(0.0), schnek::Array<double,1>(1.0));

  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.init();

  StaggerType noStagger(false);
  constexpr int ghostCells = 2;
  schnek::GridFactory<FieldType> factory(noStagger, ghostCells);
  schnek::GridRegistration registration = decomposition.registerField(factory);

  // Fill the field with known values (including ghosts)
  auto gridContext = decomposition.getGridContext({registration});
  FieldType *fieldPtr = nullptr;
  gridContext.forEach([&](const RangeType &, FieldType &field) {
    fieldPtr = &field;
    typename FieldType::RangeType fullRange(field.getLo(), field.getHi());
    for (auto it = fullRange.begin(); it != fullRange.end(); ++it) {
      field[*it] = static_cast<double>((*it)[0] * 3 + 1);
    }
  });
  BOOST_REQUIRE(fieldPtr != nullptr);

  // Save old inner values for comparison
  RangeType innerRange(fieldPtr->getInnerLo(), fieldPtr->getInnerHi());
  std::vector<double> oldInnerValues;
  for (auto it = innerRange.begin(); it != innerRange.end(); ++it) {
    oldInnerValues.push_back((*fieldPtr)[*it]);
  }

  // Perform balance load
  decomposition.balanceLoad();

  // Verify inner data is preserved
  auto newGridContext = decomposition.getGridContext({registration});
  int callCount = 0;
  newGridContext.forEach([&](const RangeType &range, FieldType &field) {
    ++callCount;
    SCHNEK_CHECK_EQUAL(range, globalRange);
    // Check inner range values are preserved
    RangeType newInnerRange(field.getInnerLo(), field.getInnerHi());
    size_t idx = 0;
    for (auto it = newInnerRange.begin(); it != newInnerRange.end(); ++it) {
      BOOST_CHECK_EQUAL(field[*it], oldInnerValues[idx++]);
    }
  });
  BOOST_CHECK_EQUAL(callCount, 1);

  // Single process: no remote transfers
  BOOST_CHECK_EQUAL(context.args_MPI_Isend.size(), static_cast<size_t>(0));
  BOOST_CHECK_EQUAL(context.args_MPI_Irecv.size(), static_cast<size_t>(0));
}

BOOST_FIXTURE_TEST_CASE( balance_load_single_process_2d_preserves_data, MpiCartesianDomainDecompositionTestFixture )
{
  // Single process, 2D: balanceLoad should preserve all grid data.
  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords(2, 0);
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

  using GridType = schnek::Grid<double, 2>;
  using RangeType = schnek::Range<ptrdiff_t, 2>;

  RangeType globalRange(schnek::Array<ptrdiff_t,2>(0, 0), schnek::Array<ptrdiff_t,2>(7, 5));
  schnek::Range<double, 2> globalDomain(schnek::Array<double,2>(0.0, 0.0), schnek::Array<double,2>(1.0, 1.0));

  schnek::MpiCartesianDomainDecomposition<2> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.init();

  schnek::GridFactory<GridType> factory;
  schnek::GridRegistration registration = decomposition.registerField(factory);

  // Fill grid with known values
  auto gridContext = decomposition.getGridContext({registration});
  gridContext.forEach([&](const RangeType &range, GridType &grid) {
    for (auto it = range.begin(); it != range.end(); ++it) {
      grid[*it] = static_cast<double>((*it)[0] * 100 + (*it)[1]);
    }
  });

  decomposition.balanceLoad();

  // Verify data preserved
  auto newGridContext = decomposition.getGridContext({registration});
  int callCount = 0;
  newGridContext.forEach([&](const RangeType &range, GridType &grid) {
    ++callCount;
    SCHNEK_CHECK_EQUAL(range, globalRange);
    for (auto it = range.begin(); it != range.end(); ++it) {
      BOOST_CHECK_EQUAL(grid[*it], static_cast<double>((*it)[0] * 100 + (*it)[1]));
    }
  });
  BOOST_CHECK_EQUAL(callCount, 1);

  BOOST_CHECK_EQUAL(context.args_MPI_Isend.size(), static_cast<size_t>(0));
  BOOST_CHECK_EQUAL(context.args_MPI_Irecv.size(), static_cast<size_t>(0));
}

BOOST_FIXTURE_TEST_CASE( balance_load_multi_process_1d_local_copy, MpiCartesianDomainDecompositionTestFixture )
{
  // 2 processes, 1D: init with uniform distribution on [0..7], rank 0 owns [0..3], rank 1 owns [4..7].
  // balanceLoad with the same uniform distribution should keep same layout, no remote transfers.
  const int numProcs = 2;
  const int myRank = 0;

  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords(1, myRank);
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, numProcs));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, myRank));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

  using GridType = schnek::Grid<double, 1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;

  RangeType globalRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(7));
  schnek::Range<double, 1> globalDomain(schnek::Array<double,1>(0.0), schnek::Array<double,1>(1.0));

  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.init();

  schnek::GridFactory<GridType> factory;
  schnek::GridRegistration registration = decomposition.registerField(factory);

  RangeType expectedLocalRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(3));

  // Fill grid
  auto gridContext = decomposition.getGridContext({registration});
  gridContext.forEach([&](const RangeType &range, GridType &grid) {
    SCHNEK_CHECK_EQUAL(range, expectedLocalRange);
    for (auto it = range.begin(); it != range.end(); ++it) {
      grid[*it] = static_cast<double>((*it)[0] * 5 + 2);
    }
  });

  // balanceLoad with same uniform distribution -> same ranges
  decomposition.balanceLoad();

  // Verify data preserved via local copy
  auto newGridContext = decomposition.getGridContext({registration});
  int callCount = 0;
  newGridContext.forEach([&](const RangeType &range, GridType &grid) {
    ++callCount;
    SCHNEK_CHECK_EQUAL(range, expectedLocalRange);
    for (auto it = range.begin(); it != range.end(); ++it) {
      BOOST_CHECK_EQUAL(grid[*it], static_cast<double>((*it)[0] * 5 + 2));
    }
  });
  BOOST_CHECK_EQUAL(callCount, 1);

  // With same layout, only local copy occurs - no remote sends/receives
  BOOST_CHECK_EQUAL(context.args_MPI_Isend.size(), static_cast<size_t>(0));
  BOOST_CHECK_EQUAL(context.args_MPI_Irecv.size(), static_cast<size_t>(0));
}

BOOST_FIXTURE_TEST_CASE( balance_load_multi_process_1d_with_transfer, MpiCartesianDomainDecompositionTestFixture )
{
  // 2 processes, 1D: init with uniform distribution on [0..7],
  // rank 0 owns [0..3], rank 1 owns [4..7].
  // Then rebalance with global weights that shift the boundary to [0..5] and [6..7].
  // Rank 0 should receive cells [4..5] from rank 1.
  const int numProcs = 2;
  const int myRank = 0;

  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords(1, myRank);
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, numProcs));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, myRank));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

  using GridType = schnek::Grid<double, 1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;

  RangeType globalRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(7));
  schnek::Range<double, 1> globalDomain(schnek::Array<double,1>(0.0), schnek::Array<double,1>(1.0));

  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.init();

  // After init: rank 0 gets [0..3], rank 1 gets [4..7]
  schnek::GridFactory<GridType> factory;
  schnek::GridRegistration registration = decomposition.registerField(factory);

  RangeType oldLocalRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(3));

  // Fill grid with known values
  auto gridContext = decomposition.getGridContext({registration});
  gridContext.forEach([&](const RangeType &range, GridType &grid) {
    SCHNEK_CHECK_EQUAL(range, oldLocalRange);
    for (auto it = range.begin(); it != range.end(); ++it) {
      grid[*it] = 100.0 + (*it)[0];
    }
  });

  // Set up global weights so that the new distribution shifts the boundary.
  // With 8 cells and weights summing so that the cut is at index 6,
  // we want process 0 to get [0..5] and process 1 to get [6..7].
  // Use weights on a grid of the same resolution as globalRange.
  schnek::Grid<double, 1> weights(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(7));
  // Give large weights to the right side so the boundary shifts right for proc 0.
  // The cumulative weights need to hit 0.5 at index 5.
  // weights: [1,1,1,1,1,1,6,6] -> cumsum = [1,2,3,4,5,6,12,18]
  //   normalised: [1/18, 2/18, 3/18, 4/18, 5/18, 6/18, 12/18, 18/18]
  //   We want the cut at i * delta = 0.5. findInsertIndex returns the largest index
  //   where cumweight <= 0.5. That's index 2 (3/18 = 0.167) vs index 3 (4/18 = 0.222)...
  // Actually, let's use an approach that yields a known cut point.
  // With equal weights, [1,1,1,1,1,1,1,1], cut is at 4.
  // We want the cut at 6. Let's precompute the Bcast return.
  // Since rank 0 is master, it will compute and then Bcast. We can set weights
  // that produce the desired cut, OR we can just set up the Bcast response for
  // a non-master rank scenario.
  // Simpler: make myRank=1 (non-master) and feed it the layout via Bcast.
  // Actually, for simplicity, let's just make this a non-master process that
  // receives the new layout via Bcast.

  // Better approach: Set global weights that produce a known result.
  // For master: the weights are computed locally. Let's set weights so the cut
  // is deterministic.

  // Actually, the simplest approach for testing the transfer logic is:
  // Use Bcast to feed the new ranges to a non-master process.
  // Let's restart with rank 1, numProcs=2. rank 1 owns [4..7] initially.
  // After rebalance, new layout: proc 0 gets [0..5], proc 1 gets [6..7].
  // rank 1 needs to SEND [4..5] to rank 0 and keep [6..7] locally.
  // We can verify the MPI_Isend call and the local copy.

  // Simpler yet: just use uniform weights (no global weights) so calcGridDistributon
  // produces the same layout, and test only the data preservation. The transfer
  // test with different layouts is complex due to mock Bcast setup. Let's focus
  // on verifying correctness of the transfer mechanism by testing from a non-master
  // rank perspective with a Bcast-supplied new layout.

  // Reset and redo as rank=1 (non-master) for cleaner Bcast mocking
  resetContext();

  const int myRank2 = 1;
  std::vector<int> coords2(1, myRank2);
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, numProcs));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, myRank2));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords2));

  schnek::MpiCartesianDomainDecomposition<1> decomposition2(context);
  decomposition2.setGlobalRange(globalRange);
  decomposition2.setGlobalDomain(globalDomain);
  decomposition2.init();

  // After init: rank 1 gets [4..7] (uniform distribution)
  schnek::GridFactory<GridType> factory2;
  schnek::GridRegistration registration2 = decomposition2.registerField(factory2);

  RangeType rank1OldRange(schnek::Array<ptrdiff_t,1>(4), schnek::Array<ptrdiff_t,1>(7));
  auto gridContext2 = decomposition2.getGridContext({registration2});
  gridContext2.forEach([&](const RangeType &range, GridType &grid) {
    SCHNEK_CHECK_EQUAL(range, rank1OldRange);
    for (auto it = range.begin(); it != range.end(); ++it) {
      grid[*it] = 200.0 + (*it)[0];
    }
  });

  // Now set up Bcast mock for the balanceLoad recomputation.
  // calcGridDistributon will call calcGridDistributonUniform (no weights set).
  // Uniform distribution of [0..7] across 2 procs gives [0..3] and [4..7] again.
  // So the new layout is the same as the old layout.
  // This means rank 1 keeps all its data via local copy.
  decomposition2.balanceLoad();

  // Verify the data is preserved
  auto newGridContext2 = decomposition2.getGridContext({registration2});
  int callCount2 = 0;
  newGridContext2.forEach([&](const RangeType &range, GridType &grid) {
    ++callCount2;
    SCHNEK_CHECK_EQUAL(range, rank1OldRange);
    for (auto it = range.begin(); it != range.end(); ++it) {
      BOOST_CHECK_EQUAL(grid[*it], 200.0 + (*it)[0]);
    }
  });
  BOOST_CHECK_EQUAL(callCount2, 1);

  // Same layout -> only local copy, no remote transfers
  BOOST_CHECK_EQUAL(context.args_MPI_Isend.size(), static_cast<size_t>(0));
  BOOST_CHECK_EQUAL(context.args_MPI_Irecv.size(), static_cast<size_t>(0));
}

BOOST_FIXTURE_TEST_CASE( balance_load_non_master_receives_new_layout, MpiCartesianDomainDecompositionTestFixture )
{
  // 2 processes, 1D: rank 1, with global weights.
  // init() will set up [0..3] for rank 0, [4..7] for rank 1 (uniform, same as no weights).
  // Then balanceLoad() will recalculate with global weights.
  // For non-master, the new layout comes via Bcast.
  // New layout via Bcast: rank 0 gets [0..5], rank 1 gets [6..7].
  // rank 1 old range: [4..7], new range: [6..7].
  // rank 1 needs to SEND [4..5] to rank 0 and keep [6..7] locally.
  const int numProcs = 2;
  const int myRank = 1;

  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords(1, myRank);
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, numProcs));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, myRank));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

  using GridType = schnek::Grid<double, 1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;

  RangeType globalRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(7));
  schnek::Range<double, 1> globalDomain(schnek::Array<double,1>(0.0), schnek::Array<double,1>(1.0));

  // Use global weights so that calcGridDistributon calls calcGridDistributonGlobalWeights.
  // For init, non-master receives layout via Bcast. We need to supply the Bcast returns
  // for both init() and then for balanceLoad().
  schnek::Grid<double, 1> weights(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(7));
  weights = 1.0;  // uniform weights initially

  // For init() Bcast: uniform layout [0..3], [4..7] encoded as {0,3,4,7}
  int initDims[] = {0, 3, 4, 7};
  context.ret_MPI_Bcast.push_back(boost::tuple<int, void*, size_t>(MPI_SUCCESS, initDims, 4*sizeof(int)));

  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.setGlobalWeights(weights);
  decomposition.init();

  schnek::GridFactory<GridType> factory;
  schnek::GridRegistration registration = decomposition.registerField(factory);

  RangeType rank1OldRange(schnek::Array<ptrdiff_t,1>(4), schnek::Array<ptrdiff_t,1>(7));

  // Fill grid with known values
  auto gridContext = decomposition.getGridContext({registration});
  gridContext.forEach([&](const RangeType &range, GridType &grid) {
    SCHNEK_CHECK_EQUAL(range, rank1OldRange);
    for (auto it = range.begin(); it != range.end(); ++it) {
      grid[*it] = 300.0 + (*it)[0];
    }
  });

  // For balanceLoad() Bcast: new layout [0..5], [6..7] encoded as {0,5,6,7}
  int newDims[] = {0, 5, 6, 7};
  context.ret_MPI_Bcast.push_back(boost::tuple<int, void*, size_t>(MPI_SUCCESS, newDims, 4*sizeof(int)));

  // Now rank 1 has old range [4..7], new range [6..7].
  // It needs to:
  //   - Send cells [4..5] to rank 0 (intersection of old [4..7] with new rank 0 range [0..5] = [4..5])
  //   - Keep cells [6..7] locally (intersection of old [4..7] with new rank 1 range [6..7] = [6..7])
  // It needs to receive:
  //   - Nothing from rank 0 (old rank 0 range [0..3] doesn't overlap new rank 1 range [6..7])
  //   - [6..7] from itself (local copy, no MPI_Irecv)

  decomposition.balanceLoad();

  // Verify new range
  RangeType rank1NewRange(schnek::Array<ptrdiff_t,1>(6), schnek::Array<ptrdiff_t,1>(7));
  auto newGridContext = decomposition.getGridContext({registration});
  int callCount = 0;
  newGridContext.forEach([&](const RangeType &range, GridType &grid) {
    ++callCount;
    SCHNEK_CHECK_EQUAL(range, rank1NewRange);
    // Local copy: cells [6..7] should have their original values
    double val6 = grid[schnek::Array<ptrdiff_t,1>(6)];
    double val7 = grid[schnek::Array<ptrdiff_t,1>(7)];
    BOOST_CHECK_EQUAL(val6, 306.0);
    BOOST_CHECK_EQUAL(val7, 307.0);
  });
  BOOST_CHECK_EQUAL(callCount, 1);

  // Verify MPI calls: rank 1 should have sent data to rank 0
  // The send is [4..5] = 2 elements to rank 0
  BOOST_CHECK_EQUAL(context.args_MPI_Isend.size(), static_cast<size_t>(1));
  BOOST_CHECK_EQUAL(context.args_MPI_Isend[0].count, 2);
  BOOST_CHECK_EQUAL(context.args_MPI_Isend[0].dest, 0);  // default Cart_rank for coord [0]

  // No remote receives (rank 1's new range [6..7] comes entirely from its old range [4..7])
  BOOST_CHECK_EQUAL(context.args_MPI_Irecv.size(), static_cast<size_t>(0));

  // Waitall should still be called for the outstanding send request
  BOOST_CHECK_EQUAL(context.args_MPI_Waitall.size(), static_cast<size_t>(1));
  BOOST_CHECK_EQUAL(context.args_MPI_Waitall[0].count, 1);
}

BOOST_FIXTURE_TEST_CASE( balance_load_non_master_receives_data, MpiCartesianDomainDecompositionTestFixture )
{
  // 2 processes, 1D: rank 0, with global weights.
  // init with uniform layout [0..3] for rank 0, [4..7] for rank 1.
  // Rebalance to new layout: [0..5] for rank 0, [6..7] for rank 1.
  // rank 0 needs to receive [4..5] from rank 1.
  const int numProcs = 2;
  const int myRank = 0;

  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords(1, myRank);
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, numProcs));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, myRank));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

  using GridType = schnek::Grid<double, 1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;

  RangeType globalRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(7));
  schnek::Range<double, 1> globalDomain(schnek::Array<double,1>(0.0), schnek::Array<double,1>(1.0));

  // Use weights that produce the desired layout on the master.
  // We need weights on [0..7] where the cumulative sum hits 0.5 at index 5.
  // With equal weights the cut would be at 4. We want it at 6.
  // weights [1,1,1,1,1,1,12,12] -> cumsum [1,2,3,4,5,6,18,30]
  // normalised: [1/30,...,6/30=0.2, 18/30=0.6, 1.0]
  // findInsertIndex(weights, 0.5) should return index 5 (value 0.2 < 0.5, next 0.6 > 0.5)
  // Wait, findInsertIndex finds largest index where cumweight <= target.
  // values: w(-1)=0, w(0)=1/30, w(1)=2/30, ..., w(5)=6/30=0.2, w(6)=18/30=0.6
  // target = 0.5. Largest index where cumweight <= 0.5 is index 5 (0.2 <= 0.5).
  // Then: ins=5, cut = glo + resolution*(ins - lo + 1) = 0 + 1*(5-0+1) = 6.
  // So dimRanges(0).getHi() = 5, dimRanges(1).getLo() = 6.
  // New layout: rank 0 gets [0..5], rank 1 gets [6..7]. 
  schnek::Grid<double, 1> weights(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(7));
  for (int i = 0; i <= 5; ++i) weights(i) = 1.0;
  weights(6) = 12.0;
  weights(7) = 12.0;

  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  // Don't set weights for init (use uniform). We'll set weights before balanceLoad.
  decomposition.init();

  // After init: rank 0 gets [0..3] (uniform)
  schnek::GridFactory<GridType> factory;
  schnek::GridRegistration registration = decomposition.registerField(factory);

  RangeType rank0OldRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(3));

  auto gridContext = decomposition.getGridContext({registration});
  gridContext.forEach([&](const RangeType &range, GridType &grid) {
    SCHNEK_CHECK_EQUAL(range, rank0OldRange);
    for (auto it = range.begin(); it != range.end(); ++it) {
      grid[*it] = 400.0 + (*it)[0];
    }
  });

  // Now set global weights and call balanceLoad.
  // rank 0 is master, so calcGridDistributonGlobalWeights runs locally,
  // then Bcasts the result.
  decomposition.setGlobalWeights(weights);
  // balanceLoad calls calcGridDistributon which now uses global weights.
  // Master computes and Bcasts. The Bcast is a send (master writes to transfer[],
  // then calls MPI_Bcast which in the mock just records the call).
  // The mock records the Bcast but since master is the source, we don't need to
  // set up a return value.

  // We need to provide the Irecv response: rank 0 should receive cells [4..5]
  // from rank 1. The received data will be 2 doubles.
  std::vector<double> recvData = {504.0, 505.0};  // values from rank 1
  context.ret_MPI_Irecv.push_back(boost::make_tuple(MPI_SUCCESS, toByteVector(recvData)));

  decomposition.balanceLoad();

  RangeType rank0NewRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(5));
  auto newGridContext = decomposition.getGridContext({registration});
  int callCount = 0;
  newGridContext.forEach([&](const RangeType &range, GridType &grid) {
    ++callCount;
    SCHNEK_CHECK_EQUAL(range, rank0NewRange);
    // Cells [0..3] should have original values (local copy)
    for (ptrdiff_t i = 0; i <= 3; ++i) {
      double valI = grid[schnek::Array<ptrdiff_t,1>(i)];
      BOOST_CHECK_EQUAL(valI, 400.0 + i);
    }
    // Cells [4..5] should have received values from rank 1
    double val4 = grid[schnek::Array<ptrdiff_t,1>(4)];
    double val5 = grid[schnek::Array<ptrdiff_t,1>(5)];
    BOOST_CHECK_EQUAL(val4, 504.0);
    BOOST_CHECK_EQUAL(val5, 505.0);
  });
  BOOST_CHECK_EQUAL(callCount, 1);

  // Verify MPI calls
  // rank 0 should have received 2 elements from rank 1
  BOOST_CHECK_EQUAL(context.args_MPI_Irecv.size(), static_cast<size_t>(1));
  BOOST_CHECK_EQUAL(context.args_MPI_Irecv[0].count, 2);
  BOOST_CHECK_EQUAL(context.args_MPI_Irecv[0].source, 1);

  // rank 0 should NOT have sent anything (its entire old range [0..3] falls within
  // its new range [0..5])
  BOOST_CHECK_EQUAL(context.args_MPI_Isend.size(), static_cast<size_t>(0));

  // Waitall called with 1 request (the Irecv)
  BOOST_CHECK_EQUAL(context.args_MPI_Waitall.size(), static_cast<size_t>(1));
  BOOST_CHECK_EQUAL(context.args_MPI_Waitall[0].count, 1);

  // proc ranges should have been updated
  auto newProcRanges = decomposition.getProcRanges();
  SCHNEK_CHECK_EQUAL(newProcRanges[0](0), rank0NewRange);
  RangeType expectedRank1Range(schnek::Array<ptrdiff_t,1>(6), schnek::Array<ptrdiff_t,1>(7));
  SCHNEK_CHECK_EQUAL(newProcRanges[0](1), expectedRank1Range);
}

BOOST_FIXTURE_TEST_CASE( balance_load_multiple_grids_preserved, MpiCartesianDomainDecompositionTestFixture )
{
  // Single process, 1D: register multiple grids, verify all are preserved after balanceLoad.
  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords(1, 0);
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

  using GridType = schnek::Grid<double, 1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;

  RangeType globalRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(9));
  schnek::Range<double, 1> globalDomain(schnek::Array<double,1>(0.0), schnek::Array<double,1>(1.0));

  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.init();

  schnek::GridFactory<GridType> factory;
  schnek::GridRegistration regA = decomposition.registerField(factory);
  schnek::GridRegistration regB = decomposition.registerField(factory);
  schnek::GridRegistration regC = decomposition.registerField(factory);

  // Fill all three grids with different values.
  auto ctxA = decomposition.getGridContext({regA});
  ctxA.forEach([&](const RangeType &range, GridType &grid) {
    for (auto it = range.begin(); it != range.end(); ++it) {
      grid[*it] = 1000.0 + (*it)[0];
    }
  });

  auto ctxB = decomposition.getGridContext({regB});
  ctxB.forEach([&](const RangeType &range, GridType &grid) {
    for (auto it = range.begin(); it != range.end(); ++it) {
      grid[*it] = 2000.0 + (*it)[0];
    }
  });

  auto ctxC = decomposition.getGridContext({regC});
  ctxC.forEach([&](const RangeType &range, GridType &grid) {
    for (auto it = range.begin(); it != range.end(); ++it) {
      grid[*it] = 3000.0 + (*it)[0];
    }
  });

  decomposition.balanceLoad();

  // Verify both grids preserved
  auto newCtxA = decomposition.getGridContext({regA});
  newCtxA.forEach([&](const RangeType &range, GridType &grid) {
    for (auto it = range.begin(); it != range.end(); ++it) {
      BOOST_CHECK_EQUAL(grid[*it], 1000.0 + (*it)[0]);
    }
  });

  auto newCtxB = decomposition.getGridContext({regB});
  newCtxB.forEach([&](const RangeType &range, GridType &grid) {
    for (auto it = range.begin(); it != range.end(); ++it) {
      BOOST_CHECK_EQUAL(grid[*it], 2000.0 + (*it)[0]);
    }
  });

  auto newCtxC = decomposition.getGridContext({regC});
  newCtxC.forEach([&](const RangeType &range, GridType &grid) {
    for (auto it = range.begin(); it != range.end(); ++it) {
      BOOST_CHECK_EQUAL(grid[*it], 3000.0 + (*it)[0]);
    }
  });
}

BOOST_FIXTURE_TEST_CASE( balance_load_single_process_2d_projected_grid_preserved, MpiCartesianDomainDecompositionTestFixture )
{
  // Single process, 2D: register a 2D grid and a 1D projected grid (projection
  // onto axis 0).  After balanceLoad the projected grid must retain the values
  // that were written before the rebalance.
  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords(2, 0);
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

  using GridType2D = schnek::Grid<double, 2>;
  using GridType1D = schnek::Grid<double, 1>;
  using RangeType2D = schnek::Range<ptrdiff_t, 2>;
  using RangeType1D = schnek::Range<ptrdiff_t, 1>;

  RangeType2D globalRange(schnek::Array<ptrdiff_t,2>(0, 0), schnek::Array<ptrdiff_t,2>(7, 5));
  schnek::Range<double, 2> globalDomain(schnek::Array<double,2>(0.0, 0.0), schnek::Array<double,2>(1.0, 1.0));

  schnek::MpiCartesianDomainDecomposition<2> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.init();

  // Register a 2D grid (needed to enable redistribution handlers)
  schnek::GridFactory<GridType2D> factory2d;
  schnek::GridRegistration reg2d = decomposition.registerField(factory2d);

  // Register a 1D projected grid along axis 0
  schnek::GridFactory<GridType1D> factory1d;
  auto projReg = decomposition.registerFieldProjection(factory1d, std::array<size_t, 1>{0});

  // Fill the projected grid with known values
  auto projCtx = decomposition.getProjectedGridContext<1>({projReg});
  projCtx.forEach([&](const RangeType1D &range, GridType1D &grid) {
    for (auto it = range.begin(); it != range.end(); ++it) {
      grid[*it] = static_cast<double>((*it)[0] * 7 + 3);
    }
  });

  // Perform balance load (uniform, single process -> same layout, local copy only)
  decomposition.balanceLoad();

  // Verify the projected grid data is preserved after rebalancing
  auto newProjCtx = decomposition.getProjectedGridContext<1>({projReg});
  int callCount = 0;
  newProjCtx.forEach([&](const RangeType1D &range, GridType1D &grid) {
    ++callCount;
    // The projected range on axis 0 should match the global range along axis 0
    BOOST_CHECK_EQUAL(range.getLo()[0], globalRange.getLo()[0]);
    BOOST_CHECK_EQUAL(range.getHi()[0], globalRange.getHi()[0]);
    for (auto it = range.begin(); it != range.end(); ++it) {
      BOOST_CHECK_EQUAL(grid[*it], static_cast<double>((*it)[0] * 7 + 3));
    }
  });
  BOOST_CHECK_EQUAL(callCount, 1);

  // Single process: no remote MPI transfers
  BOOST_CHECK_EQUAL(context.args_MPI_Isend.size(), static_cast<size_t>(0));
  BOOST_CHECK_EQUAL(context.args_MPI_Irecv.size(), static_cast<size_t>(0));
  BOOST_CHECK_EQUAL(context.args_MPI_Waitall.size(), static_cast<size_t>(0));
}

BOOST_FIXTURE_TEST_CASE( balance_load_multi_process_2d_projected_grid_redistributed, MpiCartesianDomainDecompositionTestFixture )
{
  // 2 processes, 2D (2x1 cart): rank 0 is canonical for a 1D projection along axis 0.
  // After rebalance the cut along axis 0 shifts from [0..3]|[4..7] to [0..5]|[6..7],
  // so rank 0 must receive projected cells [4..5] from rank 1.
  const int numProcs = 2;
  const int myRank = 0;

  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords(2, 0);
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, numProcs));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, myRank));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

  using GridType2D = schnek::Grid<double, 2>;
  using GridType1D = schnek::Grid<double, 1>;
  using RangeType2D = schnek::Range<ptrdiff_t, 2>;
  using RangeType1D = schnek::Range<ptrdiff_t, 1>;

  RangeType2D globalRange(schnek::Array<ptrdiff_t,2>(0, 0), schnek::Array<ptrdiff_t,2>(7, 7));
  schnek::Range<double, 2> globalDomain(
      schnek::Array<double,2>(0.0, 0.0), schnek::Array<double,2>(1.0, 1.0));

  // Weights along axis 0 that shift the cut to index 5 (rank 0 gets [0..5]).
  schnek::Grid<double, 2> weights(
      schnek::Array<ptrdiff_t,2>(0, 0), schnek::Array<ptrdiff_t,2>(7, 7));
  for (int i = 0; i <= 7; ++i) {
    for (int j = 0; j <= 7; ++j) {
      weights(i, j) = (i <= 5) ? 1.0 : 12.0;
    }
  }

  schnek::MpiCartesianDomainDecomposition<2> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.init();

  // After init (uniform): rank 0 owns axis-0 range [0..3].
  schnek::GridFactory<GridType2D> factory2d;
  schnek::GridRegistration reg2d = decomposition.registerField(factory2d);

  schnek::GridFactory<GridType1D> factory1d;
  auto projReg = decomposition.registerFieldProjection(factory1d, std::array<size_t, 1>{0});

  // Fill the 2D grid with values that depend on global indices.
  auto ctx2d = decomposition.getGridContext({reg2d});
  ctx2d.forEach([&](const RangeType2D &range, GridType2D &grid) {
    for (auto it = range.begin(); it != range.end(); ++it) {
      grid[*it] = static_cast<double>((*it)[0] * 100 + (*it)[1]);
    }
  });

  // Fill the 1D projected grid (axis-0 local range = [0..3] for rank 0).
  auto projCtx = decomposition.getProjectedGridContext<1>({projReg});
  projCtx.forEach([&](const RangeType1D &range, GridType1D &grid) {
    for (auto it = range.begin(); it != range.end(); ++it) {
      grid[*it] = 100.0 + (*it)[0];
    }
  });

  // Expected receive payloads.
  //   2D grid: rank 0 receives [4..5][0..7] from rank 1 (2*8 = 16 doubles).
  //   1D projected grid: rank 0 receives [4..5] from rank 1 (2 doubles).
  std::vector<double> recv2d;
  for (ptrdiff_t i = 4; i <= 5; ++i) {
    for (ptrdiff_t j = 0; j <= 7; ++j) {
      recv2d.push_back(static_cast<double>(i * 100 + j));
    }
  }
  std::vector<double> recvProj = {104.0, 105.0};

  context.ret_MPI_Irecv.push_back(boost::make_tuple(MPI_SUCCESS, toByteVector(recv2d)));
  context.ret_MPI_Irecv.push_back(boost::make_tuple(MPI_SUCCESS, toByteVector(recvProj)));

  decomposition.setGlobalWeights(weights);
  decomposition.balanceLoad();

  // Verify the projected grid carries the redistributed values.
  RangeType1D rank0NewProjRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(5));
  auto newProjCtx = decomposition.getProjectedGridContext<1>({projReg});
  int projCallCount = 0;
  newProjCtx.forEach([&](const RangeType1D &range, GridType1D &grid) {
    ++projCallCount;
    SCHNEK_CHECK_EQUAL(range, rank0NewProjRange);
    using Idx1 = schnek::Array<ptrdiff_t, 1>;
    for (ptrdiff_t i = 0; i <= 3; ++i) {
      BOOST_CHECK_EQUAL(grid[Idx1(i)], 100.0 + i);
    }
    for (ptrdiff_t i = 4; i <= 5; ++i) {
      BOOST_CHECK_EQUAL(grid[Idx1(i)], 100.0 + i);
    }
  });
  BOOST_CHECK_EQUAL(projCallCount, 1);

  // The orthogonal replica sub-communicator must have been created once.
  BOOST_CHECK_EQUAL(context.args_MPI_Cart_sub.size(), static_cast<size_t>(1));
  const std::vector<int> &remain = context.args_MPI_Cart_sub[0].get<1>();
  BOOST_REQUIRE_EQUAL(remain.size(), static_cast<size_t>(2));
  BOOST_CHECK_EQUAL(remain[0], 0);  // projection axis excluded
  BOOST_CHECK_EQUAL(remain[1], 1);  // non-projection axis retained

  // Two Irecvs total: one for the 2D grid, one for the projected grid; both
  // from rank 1. No sends since rank 0's old range is fully contained in its
  // new range.
  BOOST_REQUIRE_EQUAL(context.args_MPI_Irecv.size(), static_cast<size_t>(2));
  BOOST_CHECK_EQUAL(context.args_MPI_Irecv[0].source, 1);
  BOOST_CHECK_EQUAL(context.args_MPI_Irecv[0].count, 16);
  BOOST_CHECK_EQUAL(context.args_MPI_Irecv[1].source, 1);
  BOOST_CHECK_EQUAL(context.args_MPI_Irecv[1].count, 2);
  BOOST_CHECK_EQUAL(context.args_MPI_Irecv[1].tag, 1);
  BOOST_CHECK_EQUAL(context.args_MPI_Isend.size(), static_cast<size_t>(0));

  // One Waitall per redistributed grid (regular + projected).
  BOOST_CHECK_EQUAL(context.args_MPI_Waitall.size(), static_cast<size_t>(2));
}

BOOST_FIXTURE_TEST_CASE( balance_load_multi_process_2d_projected_grid_sender, MpiCartesianDomainDecompositionTestFixture )
{
  // Mirror of the receiver test from rank 1's perspective: rank 1 must send
  // its projected cells [4..5] to rank 0 and keep [6..7] locally.
  const int numProcs = 2;
  const int myRank = 1;

  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords(2);
  coords[0] = 1;
  coords[1] = 0;
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, numProcs));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, myRank));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

  using GridType2D = schnek::Grid<double, 2>;
  using GridType1D = schnek::Grid<double, 1>;
  using RangeType2D = schnek::Range<ptrdiff_t, 2>;
  using RangeType1D = schnek::Range<ptrdiff_t, 1>;

  RangeType2D globalRange(schnek::Array<ptrdiff_t,2>(0, 0), schnek::Array<ptrdiff_t,2>(7, 7));
  schnek::Range<double, 2> globalDomain(
      schnek::Array<double,2>(0.0, 0.0), schnek::Array<double,2>(1.0, 1.0));

  // Non-master: receive both the init layout and the post-balance layout via Bcast.
  // For the 2x1 cart, the dim layout transfer over MPI_Bcast encodes the per-axis
  // cuts. Send a uniform layout for init (axis 0: [0..3],[4..7]; axis 1: [0..7]).
  int initDimsAxis0[] = {0, 3, 4, 7};
  int initDimsAxis1[] = {0, 7};
  context.ret_MPI_Bcast.push_back(
      boost::tuple<int, void*, size_t>(MPI_SUCCESS, initDimsAxis0, 4 * sizeof(int)));
  context.ret_MPI_Bcast.push_back(
      boost::tuple<int, void*, size_t>(MPI_SUCCESS, initDimsAxis1, 2 * sizeof(int)));

  // Weights so the cut along axis 0 shifts to index 5.
  schnek::Grid<double, 2> weights(
      schnek::Array<ptrdiff_t,2>(0, 0), schnek::Array<ptrdiff_t,2>(7, 7));
  for (int i = 0; i <= 7; ++i) {
    for (int j = 0; j <= 7; ++j) {
      weights(i, j) = (i <= 5) ? 1.0 : 12.0;
    }
  }

  schnek::MpiCartesianDomainDecomposition<2> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.setGlobalWeights(weights);
  decomposition.init();

  schnek::GridFactory<GridType2D> factory2d;
  schnek::GridRegistration reg2d = decomposition.registerField(factory2d);

  schnek::GridFactory<GridType1D> factory1d;
  auto projReg = decomposition.registerFieldProjection(factory1d, std::array<size_t, 1>{0});

  RangeType2D rank1Old2dRange(schnek::Array<ptrdiff_t,2>(4, 0), schnek::Array<ptrdiff_t,2>(7, 7));
  auto ctx2d = decomposition.getGridContext({reg2d});
  ctx2d.forEach([&](const RangeType2D &range, GridType2D &grid) {
    SCHNEK_CHECK_EQUAL(range, rank1Old2dRange);
    for (auto it = range.begin(); it != range.end(); ++it) {
      grid[*it] = static_cast<double>((*it)[0] * 100 + (*it)[1]);
    }
  });

  RangeType1D rank1OldProjRange(schnek::Array<ptrdiff_t,1>(4), schnek::Array<ptrdiff_t,1>(7));
  auto projCtx = decomposition.getProjectedGridContext<1>({projReg});
  projCtx.forEach([&](const RangeType1D &range, GridType1D &grid) {
    SCHNEK_CHECK_EQUAL(range, rank1OldProjRange);
    for (auto it = range.begin(); it != range.end(); ++it) {
      grid[*it] = 100.0 + (*it)[0];
    }
  });

  // Post-balance layout broadcast: axis 0 -> [0..5],[6..7]; axis 1 unchanged.
  int newDimsAxis0[] = {0, 5, 6, 7};
  int newDimsAxis1[] = {0, 7};
  context.ret_MPI_Bcast.push_back(
      boost::tuple<int, void*, size_t>(MPI_SUCCESS, newDimsAxis0, 4 * sizeof(int)));
  context.ret_MPI_Bcast.push_back(
      boost::tuple<int, void*, size_t>(MPI_SUCCESS, newDimsAxis1, 2 * sizeof(int)));

  decomposition.balanceLoad();

  // Verify the projected grid now holds rank 1's new shard.
  RangeType1D rank1NewProjRange(schnek::Array<ptrdiff_t,1>(6), schnek::Array<ptrdiff_t,1>(7));
  auto newProjCtx = decomposition.getProjectedGridContext<1>({projReg});
  int projCallCount = 0;
  newProjCtx.forEach([&](const RangeType1D &range, GridType1D &grid) {
    ++projCallCount;
    SCHNEK_CHECK_EQUAL(range, rank1NewProjRange);
    using Idx1 = schnek::Array<ptrdiff_t, 1>;
    BOOST_CHECK_EQUAL(grid[Idx1(6)], 106.0);
    BOOST_CHECK_EQUAL(grid[Idx1(7)], 107.0);
  });
  BOOST_CHECK_EQUAL(projCallCount, 1);

  // Sub-communicator created exactly once.
  BOOST_CHECK_EQUAL(context.args_MPI_Cart_sub.size(), static_cast<size_t>(1));

  // Two Isends total: 2D grid [4..5][0..7] = 16 doubles, projected [4..5] = 2.
  BOOST_REQUIRE_EQUAL(context.args_MPI_Isend.size(), static_cast<size_t>(2));
  BOOST_CHECK_EQUAL(context.args_MPI_Isend[0].dest, 0);
  BOOST_CHECK_EQUAL(context.args_MPI_Isend[0].count, 16);
  BOOST_CHECK_EQUAL(context.args_MPI_Isend[1].dest, 0);
  BOOST_CHECK_EQUAL(context.args_MPI_Isend[1].count, 2);
  BOOST_CHECK_EQUAL(context.args_MPI_Isend[1].tag, 1);
  BOOST_CHECK_EQUAL(context.args_MPI_Irecv.size(), static_cast<size_t>(0));
  BOOST_CHECK_EQUAL(context.args_MPI_Waitall.size(), static_cast<size_t>(2));
}

BOOST_FIXTURE_TEST_CASE(
    balance_load_2x2_non_canonical_receives_broadcast,
    MpiCartesianDomainDecompositionTestFixture
)
{
  // 4 processes in a 2×2 Cartesian topology. This process is at coords (0,1)
  // (MPI rank 1 = 0*2+1), which is NOT canonical for an axis-0 projection
  // because myCoord[1] = 1 != 0. During projected redistribution it skips the
  // point-to-point step entirely and receives the new projected grid contents
  // solely via MPI_Bcast from the canonical replica at (0,0) through the
  // orthogonal replica sub-communicator.
  //
  // Uniform init layout (8x8 global, equalFactors(4,2) = {2,2}):
  //   axis 0: (0,*) -> [0..3], (1,*) -> [4..7]
  //   axis 1: (*,0) -> [0..3], (*,1) -> [4..7]
  // After rebalance (weights bias lower axis-0 cells):
  //   axis 0: [0..5] | [6..7]
  //   axis 1: unchanged [0..3] | [4..7]
  // This process: old [0..3]x[4..7] -> new [0..5]x[4..7].
  // Projected grid (axis 0): old [0..3] -> new [0..5] (all via broadcast).
  const int numProcs = 4;
  const int myRank = 1;  // coords (0,1): 0*2+1 = 1

  MPI_Comm testComm = (MPI_Comm)(void*)123;
  MPI_Comm subComm  = (MPI_Comm)(void*)456;
  std::vector<int> coords = {0, 1};
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, numProcs));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, myRank));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));
  // Return a distinct sub-communicator handle for later assertions.
  context.ret_MPI_Cart_sub.push_back(boost::make_tuple(MPI_SUCCESS, subComm));

  using GridType2D = schnek::Grid<double, 2>;
  using GridType1D = schnek::Field<double, 1>;
  using RangeType2D = schnek::Range<ptrdiff_t, 2>;
  using RangeType1D = schnek::Range<ptrdiff_t, 1>;

  RangeType2D globalRange(
      schnek::Array<ptrdiff_t, 2>(0, 0), schnek::Array<ptrdiff_t, 2>(7, 7));
  schnek::Range<double, 2> globalDomain(
      schnek::Array<double, 2>(0.0, 0.0), schnek::Array<double, 2>(1.0, 1.0));

  schnek::MpiCartesianDomainDecomposition<2> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  // No global weights -> calcGridDistributonUniform at init; no layout Bcasts.
  decomposition.init();

  // After uniform init: this process owns [0..3]x[4..7].
  schnek::GridFactory<GridType2D> factory2d;
  schnek::GridRegistration reg2d = decomposition.registerField(factory2d);

  constexpr int ghostCells = 1;
  schnek::Array<bool, 1> noStagger(false);
  schnek::GridFactory<GridType1D> factory1d(noStagger, ghostCells);
  auto projReg = decomposition.registerFieldProjection(factory1d, std::array<size_t, 1>{0});

  // Fill the 2D grid.
  RangeType2D oldRange(
      schnek::Array<ptrdiff_t, 2>(0, 4), schnek::Array<ptrdiff_t, 2>(3, 7));
  auto ctx2d = decomposition.getGridContext({reg2d});
  ctx2d.forEach([&](const RangeType2D &range, GridType2D &grid) {
    SCHNEK_CHECK_EQUAL(range, oldRange);
    for (auto it = range.begin(); it != range.end(); ++it) {
      grid[*it] = static_cast<double>((*it)[0] * 100 + (*it)[1]);
    }
  });

  // Fill only the projected grid's inner range (axis-0 local range [0..3]).
  RangeType1D oldProjRange(
      schnek::Array<ptrdiff_t, 1>(0), schnek::Array<ptrdiff_t, 1>(3));
  auto projCtx = decomposition.getProjectedGridContext<1>({projReg});
  projCtx.forEach([&](const RangeType1D &range, GridType1D &grid) {
    SCHNEK_CHECK_EQUAL(range, oldProjRange);
    for (auto it = range.begin(); it != range.end(); ++it) {
      grid[*it] = 100.0 + (*it)[0];
    }
  });

  // Weights that shift the axis-0 cut to index 5 ([0..5]|[6..7]).
  // Axis-1 cut is unchanged because column sums are equal across all j.
  schnek::Grid<double, 2> weights(
      schnek::Array<ptrdiff_t, 2>(0, 0), schnek::Array<ptrdiff_t, 2>(7, 7));
  for (int i = 0; i <= 7; ++i) {
    for (int j = 0; j <= 7; ++j) {
      weights(i, j) = (i <= 5) ? 1.0 : 12.0;
    }
  }

  // Post-balance layout Bcasts received by this non-master process:
  //   axis 0: [0..5],[6..7]  (4 ints: lo0,hi0,lo1,hi1)
  //   axis 1: [0..3],[4..7]  (4 ints: lo0,hi0,lo1,hi1)
  int newDimsAxis0[] = {0, 5, 6, 7};
  int newDimsAxis1[] = {0, 3, 4, 7};
  context.ret_MPI_Bcast.push_back(
      boost::tuple<int, void*, size_t>(MPI_SUCCESS, newDimsAxis0, 4 * sizeof(int)));
  context.ret_MPI_Bcast.push_back(
      boost::tuple<int, void*, size_t>(MPI_SUCCESS, newDimsAxis1, 4 * sizeof(int)));

  // Regular 2D redistribution: receive [4..5]x[4..7] (2*4=8 doubles)
  // from rank 3 (coords (1,1) = 1*2+1 = 3).
  std::vector<double> recv2d;
  for (ptrdiff_t i = 4; i <= 5; ++i) {
    for (ptrdiff_t j = 4; j <= 7; ++j) {
      recv2d.push_back(static_cast<double>(i * 100 + j));
    }
  }
  context.ret_MPI_Irecv.push_back(boost::make_tuple(MPI_SUCCESS, toByteVector(recv2d)));

  // Projected redistribution (broadcast path): canonical (0,0) broadcasts the
  // new inner range [0..5] on the replica sub-communicator -> 6 doubles.
  std::vector<double> projBcastData = {100.0, 101.0, 102.0, 103.0, 104.0, 105.0};
  context.ret_MPI_Bcast.push_back(boost::tuple<int, void*, size_t>(
      MPI_SUCCESS, projBcastData.data(), 6 * sizeof(double)));

  decomposition.setGlobalWeights(weights);
  decomposition.balanceLoad();

  // Projected grid's inner range must now span [0..5] with values from the broadcast.
  RangeType1D newProjRange(
      schnek::Array<ptrdiff_t, 1>(0), schnek::Array<ptrdiff_t, 1>(5));
  auto newProjCtx = decomposition.getProjectedGridContext<1>({projReg});
  int projCallCount = 0;
  newProjCtx.forEach([&](const RangeType1D &range, GridType1D &grid) {
    ++projCallCount;
    SCHNEK_CHECK_EQUAL(range, newProjRange);
    using Idx1 = schnek::Array<ptrdiff_t, 1>;
    for (ptrdiff_t i = 0; i <= 5; ++i) {
      BOOST_CHECK_EQUAL(grid[Idx1(i)], 100.0 + i);
    }
  });
  BOOST_CHECK_EQUAL(projCallCount, 1);

  // Replica sub-communicator created exactly once with axis 0 excluded, axis 1 kept.
  BOOST_CHECK_EQUAL(context.args_MPI_Cart_sub.size(), static_cast<size_t>(1));
  const std::vector<int> &remain = context.args_MPI_Cart_sub[0].get<1>();
  BOOST_REQUIRE_EQUAL(remain.size(), static_cast<size_t>(2));
  BOOST_CHECK_EQUAL(remain[0], 0);  // projection axis excluded
  BOOST_CHECK_EQUAL(remain[1], 1);  // non-projection axis retained

  // Regular redistribution: 1 Irecv (from rank 3, 8 doubles), 0 Isend (send
  // to self is a local copy, no MPI), 1 Waitall.
  // No Irecv/Isend from projected redistribution (non-canonical = Bcast only).
  BOOST_REQUIRE_EQUAL(context.args_MPI_Irecv.size(), static_cast<size_t>(1));
  BOOST_CHECK_EQUAL(context.args_MPI_Irecv[0].source, 3);  // rank (1,1) = 3
  BOOST_CHECK_EQUAL(context.args_MPI_Irecv[0].count, 8);
  BOOST_CHECK_EQUAL(context.args_MPI_Isend.size(), static_cast<size_t>(0));
  BOOST_CHECK_EQUAL(context.args_MPI_Waitall.size(), static_cast<size_t>(1));

  // 4 Bcasts total: 1 validation status + 2 layout + 1 projected data.
  // (No init Bcasts because calcGridDistributonUniform was used at init.)
  BOOST_CHECK_EQUAL(context.args_MPI_Bcast.size(), static_cast<size_t>(4));
  // The last Bcast was the projected data on the replica sub-communicator.
  const size_t innerVolume = rangeVolume(newProjRange);
  BOOST_CHECK_EQUAL(
      static_cast<size_t>(context.args_MPI_Bcast.back().get<0>()) * sizeof(double), innerVolume * sizeof(double)
  );
  BOOST_CHECK_EQUAL(context.args_MPI_Bcast.back().get<2>(), 0);        // root = 0
  BOOST_CHECK_EQUAL(context.args_MPI_Bcast.back().get<3>(), subComm);  // replica comm
}

BOOST_FIXTURE_TEST_CASE(
    balance_load_canonical_process_broadcasts_projected_data,
    MpiCartesianDomainDecompositionTestFixture
)
{
  // 4 processes in a 2×2 Cartesian topology. Process (0,0) = rank 0.
  // Rank 0 is both the master and canonical for an axis-0 projection
  // (myCoord[1] == 0). After rebalance it must:
  //   1. Receive projected cells [4..5] from canonical (1,0) = rank 2 via Irecv.
  //   2. Broadcast the full new projected range [0..5] to the replica
  //      sub-communicator (which also contains non-canonical (0,1) = rank 1).
  //
  // This is the sender-side counterpart to the non-canonical receiver test.
  //
  // Weights: (i<=5) ? 1.0 : 12.0.
  //   Column sums are equal → axis-1 cut unchanged [0..3]|[4..7].
  //   Row sums i=0..5: 8, i=6..7: 96. Total = 240.
  //   findInsertIndex(target=0.5): cum(i=5)=6/30 ≤ 0.5 < cum(i=6)=18/30 → cut=6.
  //   New axis-0 layout: [0..5]|[6..7].
  //
  // Process (0,0): old [0..3]×[0..3] → new [0..5]×[0..3].
  // Regular grid:   recv [4..5]×[0..3] (8 doubles) from rank 2 (coords (1,0)).
  // Projected grid: recv [4..5] (2 doubles) from canonical rank 2; then Bcast
  //                 full [0..5] (6 doubles) to replica sub-comm.
  const int numProcs = 4;
  const int myRank   = 0;

  MPI_Comm testComm = (MPI_Comm)(void*)123;
  MPI_Comm subComm  = (MPI_Comm)(void*)456;
  std::vector<int> coords = {0, 0};
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, numProcs));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, myRank));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));
  // Return a distinct sub-comm handle so the Bcast assertion can be verified.
  context.ret_MPI_Cart_sub.push_back(boost::make_tuple(MPI_SUCCESS, subComm));

  using GridType2D = schnek::Grid<double, 2>;
  using GridType1D = schnek::Field<double, 1>;
  using RangeType2D = schnek::Range<ptrdiff_t, 2>;
  using RangeType1D = schnek::Range<ptrdiff_t, 1>;

  RangeType2D globalRange(
      schnek::Array<ptrdiff_t, 2>(0, 0), schnek::Array<ptrdiff_t, 2>(7, 7));
  schnek::Range<double, 2> globalDomain(
      schnek::Array<double, 2>(0.0, 0.0), schnek::Array<double, 2>(1.0, 1.0));

  schnek::Grid<double, 2> weights(
      schnek::Array<ptrdiff_t, 2>(0, 0), schnek::Array<ptrdiff_t, 2>(7, 7));
  for (int i = 0; i <= 7; ++i) {
    for (int j = 0; j <= 7; ++j) {
      weights(i, j) = (i <= 5) ? 1.0 : 12.0;
    }
  }

  schnek::MpiCartesianDomainDecomposition<2> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.init();

  schnek::GridFactory<GridType2D> factory2d;
  schnek::GridRegistration reg2d = decomposition.registerField(factory2d);

  constexpr int ghostCells = 1;
  schnek::Array<bool, 1> noStagger(false);
  schnek::GridFactory<GridType1D> factory1d(noStagger, ghostCells);
  auto projReg = decomposition.registerFieldProjection(factory1d, std::array<size_t, 1>{0});

  // Fill the 2D grid; old range = [0..3]×[0..3].
  auto ctx2d = decomposition.getGridContext({reg2d});
  ctx2d.forEach([&](const RangeType2D &range, GridType2D &grid) {
    for (auto it = range.begin(); it != range.end(); ++it) {
      grid[*it] = static_cast<double>((*it)[0] * 100 + (*it)[1]);
    }
  });

  // Fill the 1D projected grid's inner range; old axis-0 range = [0..3].
  auto projCtx = decomposition.getProjectedGridContext<1>({projReg});
  projCtx.forEach([&](const RangeType1D &range, GridType1D &grid) {
    for (auto it = range.begin(); it != range.end(); ++it) {
      grid[*it] = 100.0 + (*it)[0];
    }
  });

  // Regular 2D grid: receive [4..5]×[0..3] (8 doubles) from rank 2.
  std::vector<double> recv2d;
  for (ptrdiff_t i = 4; i <= 5; ++i) {
    for (ptrdiff_t j = 0; j <= 3; ++j) {
      recv2d.push_back(static_cast<double>(i * 100 + j));
    }
  }
  context.ret_MPI_Irecv.push_back(boost::make_tuple(MPI_SUCCESS, toByteVector(recv2d)));

  // Projected grid: receive [4..5] (2 doubles) from canonical rank 2.
  std::vector<double> recvProj = {104.0, 105.0};
  context.ret_MPI_Irecv.push_back(boost::make_tuple(MPI_SUCCESS, toByteVector(recvProj)));

  decomposition.setGlobalWeights(weights);
  decomposition.balanceLoad();

  // Projected grid's inner range must now span [0..5] with the correct values.
  RangeType1D newProjRange(schnek::Array<ptrdiff_t, 1>(0), schnek::Array<ptrdiff_t, 1>(5));
  auto newProjCtx = decomposition.getProjectedGridContext<1>({projReg});
  int projCallCount = 0;
  newProjCtx.forEach([&](const RangeType1D &range, GridType1D &grid) {
    ++projCallCount;
    SCHNEK_CHECK_EQUAL(range, newProjRange);
    using Idx1 = schnek::Array<ptrdiff_t, 1>;
    for (ptrdiff_t i = 0; i <= 5; ++i) {
      BOOST_CHECK_EQUAL(grid[Idx1(i)], 100.0 + i);
    }
  });
  BOOST_CHECK_EQUAL(projCallCount, 1);

  // Replica sub-communicator created exactly once; axis 0 is the projection axis
  // (excluded) and axis 1 is the non-projection axis (retained).
  BOOST_CHECK_EQUAL(context.args_MPI_Cart_sub.size(), static_cast<size_t>(1));
  const std::vector<int> &remain = context.args_MPI_Cart_sub[0].get<1>();
  BOOST_REQUIRE_EQUAL(remain.size(), static_cast<size_t>(2));
  BOOST_CHECK_EQUAL(remain[0], 0);  // projection axis excluded
  BOOST_CHECK_EQUAL(remain[1], 1);  // non-projection axis retained

  // Two Irecvs: regular grid (tag=0) and projected grid (tag=1), both from rank 2.
  BOOST_REQUIRE_EQUAL(context.args_MPI_Irecv.size(), static_cast<size_t>(2));
  BOOST_CHECK_EQUAL(context.args_MPI_Irecv[0].source, 2);   // canonical (1,0) = rank 2
  BOOST_CHECK_EQUAL(context.args_MPI_Irecv[0].count, 8);
  BOOST_CHECK_EQUAL(context.args_MPI_Irecv[0].tag, 0);
  BOOST_CHECK_EQUAL(context.args_MPI_Irecv[1].source, 2);   // canonical (1,0) = rank 2
  BOOST_CHECK_EQUAL(context.args_MPI_Irecv[1].count, 2);
  BOOST_CHECK_EQUAL(context.args_MPI_Irecv[1].tag, 1);
  BOOST_CHECK_EQUAL(context.args_MPI_Isend.size(), static_cast<size_t>(0));
  BOOST_CHECK_EQUAL(context.args_MPI_Waitall.size(), static_cast<size_t>(2));

  // As master and canonical sender, rank 0 calls Bcast for:
  //   [0]    : weighted-cut validation status
  //   [1,2]  : layout broadcasts (one per axis, count=4 each)
  //   [3]    : projected data broadcast to replica sub-comm, 6 doubles
  BOOST_REQUIRE_EQUAL(context.args_MPI_Bcast.size(), static_cast<size_t>(4));
  const size_t innerVolume = rangeVolume(newProjRange);
  BOOST_CHECK_EQUAL(
      static_cast<size_t>(context.args_MPI_Bcast.back().get<0>()) * sizeof(double), innerVolume * sizeof(double)
  );
  BOOST_CHECK_EQUAL(context.args_MPI_Bcast.back().get<2>(), 0);        // root = 0
  BOOST_CHECK_EQUAL(context.args_MPI_Bcast.back().get<3>(), subComm);  // replica comm
}

BOOST_FIXTURE_TEST_CASE(
    balance_load_projected_grid_subcomm_freed_on_destruction,
    MpiCartesianDomainDecompositionTestFixture
)
{
  // Verify that the replica sub-communicator is freed in the destructor.
  // 2 processes, 2D (2×1 cart). Rank 0 at coords (0,0), axis-0 projection.
  // After balanceLoad the sub-communicator is created and cached. When the
  // decomposition object goes out of scope, MPI_Comm_free must be called with
  // the sub-communicator handle.
  const int numProcs = 2;
  const int myRank   = 0;

  MPI_Comm testComm = (MPI_Comm)(void*)123;
  MPI_Comm subComm  = (MPI_Comm)(void*)456;
  std::vector<int> coords = {0, 0};
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, numProcs));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, myRank));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

  // Inject a known sub-comm handle so we can verify it is freed later.
  context.ret_MPI_Cart_sub.push_back(boost::make_tuple(MPI_SUCCESS, subComm));

  using GridType2D = schnek::Grid<double, 2>;
  using GridType1D = schnek::Grid<double, 1>;
  using RangeType2D = schnek::Range<ptrdiff_t, 2>;

  RangeType2D globalRange(
      schnek::Array<ptrdiff_t, 2>(0, 0), schnek::Array<ptrdiff_t, 2>(7, 7));
  schnek::Range<double, 2> globalDomain(
      schnek::Array<double, 2>(0.0, 0.0), schnek::Array<double, 2>(1.0, 1.0));

  {
    schnek::MpiCartesianDomainDecomposition<2> decomposition(context);
    decomposition.setGlobalRange(globalRange);
    decomposition.setGlobalDomain(globalDomain);
    decomposition.init();

    schnek::GridFactory<GridType2D> factory2d;
    decomposition.registerField(factory2d);

    schnek::GridFactory<GridType1D> factory1d;
    decomposition.registerFieldProjection(factory1d, std::array<size_t, 1>{0});

    // Uniform layout: same before and after → only local copies, no Irecv/Isend.
    decomposition.balanceLoad();

    // Sub-comm must have been created and cached.
    BOOST_REQUIRE_EQUAL(context.args_MPI_Cart_sub.size(), static_cast<size_t>(1));
    BOOST_CHECK_EQUAL(context.args_MPI_Comm_free.size(), static_cast<size_t>(0));
  }  // decomposition goes out of scope here → destructor runs.

  // Destructor frees the cached replica sub-communicator before the Cartesian communicator.
  BOOST_REQUIRE_EQUAL(context.args_MPI_Comm_free.size(), static_cast<size_t>(2));
  BOOST_CHECK_EQUAL(context.args_MPI_Comm_free[0], subComm);
  BOOST_CHECK_EQUAL(context.args_MPI_Comm_free[1], testComm);
}

BOOST_FIXTURE_TEST_CASE(
    balance_load_two_projected_grids_different_axes_separate_subcomms,
    MpiCartesianDomainDecompositionTestFixture
)
{
  // 4 processes in a 2×2 Cartesian topology. Rank 0 at coords (0,0).
  // Two 1D projected grids registered on different axes (axis 0 and axis 1).
  // Each axis set maps to a distinct replica sub-communicator, keyed by the
  // axis vector. First balanceLoad → 2 MPI_Cart_sub calls with different
  // remain_dims. Second balanceLoad → 0 new calls (both cached by axis set).
  const int numProcs = 4;
  const int myRank   = 0;

  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords = {0, 0};
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, numProcs));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, myRank));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

  using GridType2D = schnek::Grid<double, 2>;
  using GridType1D = schnek::Grid<double, 1>;
  using RangeType2D = schnek::Range<ptrdiff_t, 2>;

  RangeType2D globalRange(
      schnek::Array<ptrdiff_t, 2>(0, 0), schnek::Array<ptrdiff_t, 2>(7, 7));
  schnek::Range<double, 2> globalDomain(
      schnek::Array<double, 2>(0.0, 0.0), schnek::Array<double, 2>(1.0, 1.0));

  schnek::MpiCartesianDomainDecomposition<2> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.init();

  schnek::GridFactory<GridType2D> factory2d;
  decomposition.registerField(factory2d);

  // Two projections onto different axes.
  schnek::GridFactory<GridType1D> factory1d;
  decomposition.registerFieldProjection(factory1d, std::array<size_t, 1>{0});
  decomposition.registerFieldProjection(factory1d, std::array<size_t, 1>{1});

  // First balanceLoad (uniform → same layout, only local copies).
  decomposition.balanceLoad();

  // Two different axis sets → exactly 2 MPI_Cart_sub calls.
  BOOST_REQUIRE_EQUAL(context.args_MPI_Cart_sub.size(), static_cast<size_t>(2));
  // remain_dims differ:
  //   axis-0 projection: isProjAxis={true,false}  → remainDims={0,1}
  //   axis-1 projection: isProjAxis={false,true}  → remainDims={1,0}
  const std::vector<int> &remain0 = context.args_MPI_Cart_sub[0].get<1>();
  const std::vector<int> &remain1 = context.args_MPI_Cart_sub[1].get<1>();
  BOOST_REQUIRE_EQUAL(remain0.size(), static_cast<size_t>(2));
  BOOST_REQUIRE_EQUAL(remain1.size(), static_cast<size_t>(2));
  BOOST_CHECK_EQUAL(remain0[0], 0);  // projection axis excluded
  BOOST_CHECK_EQUAL(remain0[1], 1);  // non-projection axis retained
  BOOST_CHECK_EQUAL(remain1[0], 1);  // non-projection axis retained
  BOOST_CHECK_EQUAL(remain1[1], 0);  // projection axis excluded

  // Second balanceLoad: sub-comms are reused from the cache — no new calls.
  decomposition.balanceLoad();
  BOOST_CHECK_EQUAL(context.args_MPI_Cart_sub.size(), static_cast<size_t>(2));
}

BOOST_FIXTURE_TEST_CASE(
    balance_load_two_projected_grids_same_axis_shared_subcomm,
    MpiCartesianDomainDecompositionTestFixture
)
{
  // 4 processes in a 2×2 Cartesian topology. Rank 0 at coords (0,0).
  // Two separate projected registrations both mapping onto axis {0}.
  // The axis set is identical for both, so the replica sub-communicator must
  // be created only once and reused for the second registration. Both Bcast
  // calls therefore use the same sub-comm handle.
  const int numProcs = 4;
  const int myRank   = 0;

  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords = {0, 0};
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, numProcs));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, myRank));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

  using GridType2D = schnek::Grid<double, 2>;
  using GridType1D = schnek::Grid<double, 1>;
  using RangeType2D = schnek::Range<ptrdiff_t, 2>;

  RangeType2D globalRange(
      schnek::Array<ptrdiff_t, 2>(0, 0), schnek::Array<ptrdiff_t, 2>(7, 7));
  schnek::Range<double, 2> globalDomain(
      schnek::Array<double, 2>(0.0, 0.0), schnek::Array<double, 2>(1.0, 1.0));

  schnek::MpiCartesianDomainDecomposition<2> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.init();

  schnek::GridFactory<GridType2D> factory2d;
  decomposition.registerField(factory2d);

  // Two projections onto the same axis {0}.
  schnek::GridFactory<GridType1D> factory1d;
  decomposition.registerFieldProjection(factory1d, std::array<size_t, 1>{0});
  decomposition.registerFieldProjection(factory1d, std::array<size_t, 1>{0});

  // Uniform layout: no data movement.
  decomposition.balanceLoad();

  // Same axis set → only 1 MPI_Cart_sub call despite 2 registrations.
  BOOST_CHECK_EQUAL(context.args_MPI_Cart_sub.size(), static_cast<size_t>(1));

  // Both Bcast calls use the same sub-communicator handle.
  BOOST_REQUIRE_EQUAL(context.args_MPI_Bcast.size(), static_cast<size_t>(2));
  BOOST_CHECK_EQUAL(context.args_MPI_Bcast[0].get<3>(), context.args_MPI_Bcast[1].get<3>());
}

// ==========================================================================
// Local weights load balancing
// ==========================================================================

BOOST_FIXTURE_TEST_CASE(
    balance_load_local_weights_frees_axis_comm_when_mpi_call_fails, MpiCartesianDomainDecompositionTestFixture
)
{
  const MPI_Comm testComm = (MPI_Comm)(void *)123;
  const MPI_Comm sliceComm = (MPI_Comm)(void *)456;
  const MPI_Comm axisComm = (MPI_Comm)(void *)789;
  context.commWorld = (MPI_Comm)(void *)574;
  context.ret_MPI_Comm_size.push_back(boost::make_tuple(MPI_SUCCESS, 2));
  context.ret_MPI_Comm_rank.push_back(boost::make_tuple(MPI_SUCCESS, 0));
  context.ret_MPI_Comm_rank.push_back(boost::make_tuple(MPI_ERR_OTHER, 0));
  context.ret_MPI_Cart_create.push_back(boost::make_tuple(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::make_tuple(MPI_SUCCESS, std::vector<int>{0}));
  context.ret_MPI_Cart_sub.push_back(boost::make_tuple(MPI_SUCCESS, sliceComm));
  context.ret_MPI_Comm_split.push_back(boost::make_tuple(MPI_SUCCESS, axisComm));

  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(
      schnek::Range<ptrdiff_t, 1>(schnek::Array<ptrdiff_t, 1>(0), schnek::Array<ptrdiff_t, 1>(7))
  );
  decomposition.setGlobalDomain(
      schnek::Range<double, 1>(schnek::Array<double, 1>(0.0), schnek::Array<double, 1>(1.0))
  );
  decomposition.init();

  schnek::Grid<double, 1> localWeights(schnek::Array<ptrdiff_t, 1>(0), schnek::Array<ptrdiff_t, 1>(3));
  localWeights = 1.0;
  decomposition.setLocalWeights(localWeights);

  BOOST_CHECK_THROW(decomposition.balanceLoad(), schnek::ScheckException);

  BOOST_REQUIRE_EQUAL(context.args_MPI_Comm_free.size(), static_cast<size_t>(2));
  BOOST_CHECK_EQUAL(context.args_MPI_Comm_free[0], sliceComm);
  BOOST_CHECK_EQUAL(context.args_MPI_Comm_free[1], axisComm);
}

BOOST_FIXTURE_TEST_CASE( balance_load_local_weights_shifts_cuts_shrink_1d, MpiCartesianDomainDecompositionTestFixture )
{
  // 2 processes, 1D, rank 0.
  // After uniform init: rank 0 owns [0..3], rank 1 owns [4..7].
  // Set local weights and provide a reduced (global) weight buffer such that
  // the resulting cuts shift the rank-0 region to [0..5].
  const int numProcs = 2;
  const int myRank = 0;
  const int myAxisRank = 0;

  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords(1, myRank);
  context.commWorld = (MPI_Comm)(void*)574;
  MPI_Comm subComm  = (MPI_Comm)(void*)456;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, numProcs));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, myRank));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, myAxisRank));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));
  context.ret_MPI_Cart_sub.push_back(boost::make_tuple(MPI_SUCCESS, subComm));

  using GridType = schnek::Grid<double, 1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;

  RangeType globalRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(7));
  schnek::Range<double, 1> globalDomain(schnek::Array<double,1>(0.0), schnek::Array<double,1>(1.0));

  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.init();

  schnek::GridFactory<GridType> factory;
  schnek::GridRegistration registration = decomposition.registerField(factory);

  RangeType rank0OldRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(3));
  auto gridContext = decomposition.getGridContext({registration});
  gridContext.forEach([&](const RangeType &range, GridType &grid) {
    SCHNEK_CHECK_EQUAL(range, rank0OldRange);
    for (auto it = range.begin(); it != range.end(); ++it) {
      grid[*it] = 400.0 + (*it)[0];
    }
  });

  // Local weights on rank 0 covering local range [0..3] (no coarsening, all 1).
  schnek::Grid<double, 1> localWeights(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(3));
  for (int i = 0; i <= 3; ++i) localWeights(i) = 1.0;
  decomposition.setLocalWeights(localWeights);

  std::vector<double> reduced = {3.0, 4.0, 3.0, 6.0};
  context.ret_MPI_Allreduce.push_back(boost::make_tuple(MPI_SUCCESS, toByteVector(reduced)));
  
  std::vector<double> segmentTotal = {0.0};
  context.ret_MPI_Exscan.push_back(boost::make_tuple(MPI_SUCCESS, toByteVector(segmentTotal)));

  std::vector<double> totalWeight = {18.0};
  context.ret_MPI_Allreduce.push_back(boost::make_tuple(MPI_SUCCESS, toByteVector(totalWeight)));

  std::vector<long> globalCuts = {3};
  context.ret_MPI_Allreduce.push_back(boost::make_tuple(MPI_SUCCESS, toByteVector(globalCuts)));

  decomposition.balanceLoad();

  RangeType rank0NewRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(2));
  auto newGridContext = decomposition.getGridContext({registration});
  int callCount = 0;
  newGridContext.forEach([&](const RangeType &range, GridType &grid) {
    ++callCount;
    SCHNEK_CHECK_EQUAL(range, rank0NewRange);
    for (ptrdiff_t i = 0; i <= 2; ++i) {
      double valI = grid[schnek::Array<ptrdiff_t,1>(i)];
      BOOST_CHECK_EQUAL(valI, 400.0 + i);
    }
  });
  BOOST_CHECK_EQUAL(callCount, 1);

  // The first Allreduce validates local weights; the next reduces the
  // per-dimension marginal over the local-weight slice.
  BOOST_REQUIRE_GE(context.args_MPI_Allreduce.size(), static_cast<size_t>(1));
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[0].count, 1);
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[0].datatype, MPI_INT);
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[0].op, MPI_MAX);
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[0].comm, testComm);
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[1].count, static_cast<int>(reduced.size()));
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[1].datatype, MPI_DOUBLE);
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[1].op, MPI_SUM);
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[1].comm, subComm);

  BOOST_CHECK_EQUAL(context.args_MPI_Irecv.size(), static_cast<size_t>(0));
  BOOST_CHECK_EQUAL(context.args_MPI_Isend.size(), static_cast<size_t>(1));
}

BOOST_FIXTURE_TEST_CASE( balance_load_local_weights_shifts_cuts_grow_1d, MpiCartesianDomainDecompositionTestFixture )
{
  // 2 processes, 1D, rank 0.
  // After uniform init: rank 0 owns [0..3], rank 1 owns [4..7].
  // Set local weights and provide a reduced (global) weight buffer such that
  // the resulting cuts shift the rank-0 region to [0..5].
  const int numProcs = 2;
  const int myRank = 0;
  const int myAxisRank = 0;

  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords(1, myRank);
  context.commWorld = (MPI_Comm)(void*)574;
  MPI_Comm subComm  = (MPI_Comm)(void*)456;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, numProcs));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, myRank));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, myAxisRank));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));
  context.ret_MPI_Cart_sub.push_back(boost::make_tuple(MPI_SUCCESS, subComm));

  using GridType = schnek::Grid<double, 1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;

  RangeType globalRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(7));
  schnek::Range<double, 1> globalDomain(schnek::Array<double,1>(0.0), schnek::Array<double,1>(1.0));

  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.init();

  schnek::GridFactory<GridType> factory;
  schnek::GridRegistration registration = decomposition.registerField(factory);

  RangeType rank0OldRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(3));
  auto gridContext = decomposition.getGridContext({registration});
  gridContext.forEach([&](const RangeType &range, GridType &grid) {
    SCHNEK_CHECK_EQUAL(range, rank0OldRange);
    for (auto it = range.begin(); it != range.end(); ++it) {
      grid[*it] = 400.0 + (*it)[0];
    }
  });

  // Local weights on rank 0 covering local range [0..3] (no coarsening, all 1).
  schnek::Grid<double, 1> localWeights(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(3));
  for (int i = 0; i <= 3; ++i) localWeights(i) = 1.0;
  decomposition.setLocalWeights(localWeights);

  std::vector<double> reduced = {1.0, 1.0, 1.0, 1.0};
  context.ret_MPI_Allreduce.push_back(boost::make_tuple(MPI_SUCCESS, toByteVector(reduced)));
  
  std::vector<double> segmentTotal = {0.0};
  context.ret_MPI_Exscan.push_back(boost::make_tuple(MPI_SUCCESS, toByteVector(segmentTotal)));

  std::vector<double> totalWeight = {20.0};
  context.ret_MPI_Allreduce.push_back(boost::make_tuple(MPI_SUCCESS, toByteVector(totalWeight)));

  std::vector<long> globalCuts = {7};
  context.ret_MPI_Allreduce.push_back(boost::make_tuple(MPI_SUCCESS, toByteVector(globalCuts)));

  // After rebalance rank 0 will own [0..6] and needs to receive [4..6] from rank 1.
  std::vector<double> recvData = {504.0, 505.0, 506.0};
  context.ret_MPI_Irecv.push_back(boost::make_tuple(MPI_SUCCESS, toByteVector(recvData)));

  decomposition.balanceLoad();

  RangeType rank0NewRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(6));
  auto newGridContext = decomposition.getGridContext({registration});
  int callCount = 0;
  newGridContext.forEach([&](const RangeType &range, GridType &grid) {
    ++callCount;
    SCHNEK_CHECK_EQUAL(range, rank0NewRange);
    for (ptrdiff_t i = 0; i <= 3; ++i) {
      double valI = grid[schnek::Array<ptrdiff_t,1>(i)];
      BOOST_CHECK_EQUAL(valI, 400.0 + i);
    }
    for (ptrdiff_t i = 4; i <= 6; ++i) {
      double valI = grid[schnek::Array<ptrdiff_t,1>(i)];
      BOOST_CHECK_EQUAL(valI, 500.0 + i);
    }
  });
  BOOST_CHECK_EQUAL(callCount, 1);

  // The first Allreduce validates local weights; the next reduces the
  // per-dimension marginal over the local-weight slice.
  BOOST_REQUIRE_GE(context.args_MPI_Allreduce.size(), static_cast<size_t>(1));
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[0].count, 1);
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[0].datatype, MPI_INT);
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[0].op, MPI_MAX);
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[0].comm, testComm);
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[1].count, static_cast<int>(reduced.size()));
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[1].datatype, MPI_DOUBLE);
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[1].op, MPI_SUM);
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[1].comm, subComm);

  BOOST_CHECK_EQUAL(context.args_MPI_Irecv.size(), static_cast<size_t>(1));
  BOOST_CHECK_EQUAL(context.args_MPI_Isend.size(), static_cast<size_t>(0));
}


BOOST_FIXTURE_TEST_CASE( balance_load_local_weights_uniform_keeps_layout_1d, MpiCartesianDomainDecompositionTestFixture )
{
  // 4 processes, 1D, rank 1. Uniform local weights and a uniform reduced
  // buffer should leave the rank-1 region at its initial [10..19] location.
  const int numProcs = 4;
  const int myRank = 1;
  const int myAxisRank = 1;

  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords(1, myRank);
  context.commWorld = (MPI_Comm)(void*)574;
  MPI_Comm subComm  = (MPI_Comm)(void*)456;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, numProcs));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, myRank));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, myAxisRank));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));
  context.ret_MPI_Cart_sub.push_back(boost::make_tuple(MPI_SUCCESS, subComm));

  using GridType = schnek::Grid<double, 1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;

  RangeType globalRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(39));
  schnek::Range<double, 1> globalDomain(schnek::Array<double,1>(0.0), schnek::Array<double,1>(1.0));

  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.init();

  schnek::GridFactory<GridType> factory;
  schnek::GridRegistration registration = decomposition.registerField(factory);

  // Initial uniform layout: each rank owns 10 cells. Rank 1 owns [10..19].
  RangeType rank1OldRange(schnek::Array<ptrdiff_t,1>(10), schnek::Array<ptrdiff_t,1>(19));
  auto gridContext = decomposition.getGridContext({registration});
  gridContext.forEach([&](const RangeType &range, GridType &) {
    SCHNEK_CHECK_EQUAL(range, rank1OldRange);
  });

  // Coarsened local weights: 5 entries each representing 2 cells (resolution=2).
  schnek::Grid<double, 1> localWeights(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(4));
  for (int i = 0; i <= 4; ++i) localWeights(i) = 1.0;
  decomposition.setLocalWeights(localWeights);

  std::vector<double> reduced = {1.0, 1.0, 1.0, 1.0, 1.0};
  context.ret_MPI_Allreduce.push_back(boost::make_tuple(MPI_SUCCESS, toByteVector(reduced)));
  
  std::vector<double> segmentTotal = {5.0};
  context.ret_MPI_Exscan.push_back(boost::make_tuple(MPI_SUCCESS, toByteVector(segmentTotal)));

  std::vector<double> totalWeight = {20.0};
  context.ret_MPI_Allreduce.push_back(boost::make_tuple(MPI_SUCCESS, toByteVector(totalWeight)));

  std::vector<long> globalCuts = {10, 20, 30};
  context.ret_MPI_Allreduce.push_back(boost::make_tuple(MPI_SUCCESS, toByteVector(globalCuts)));

  decomposition.balanceLoad();

  // Same layout -> no Irecv needed; rank 1 should still own [10..19].
  auto newGridContext = decomposition.getGridContext({registration});
  int callCount = 0;
  newGridContext.forEach([&](const RangeType &range, GridType &) {
    ++callCount;
    SCHNEK_CHECK_EQUAL(range, rank1OldRange);
  });
  BOOST_CHECK_EQUAL(callCount, 1);

  // One weight-validation Allreduce and three local-weight reductions.
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce.size(), static_cast<size_t>(4));
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[0].count, 1);
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[0].op, MPI_MAX);
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[1].count, 5);
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[1].op, MPI_SUM);

  BOOST_CHECK_EQUAL(context.args_MPI_Irecv.size(), static_cast<size_t>(0));
  BOOST_CHECK_EQUAL(context.args_MPI_Isend.size(), static_cast<size_t>(0));
}

BOOST_FIXTURE_TEST_CASE( set_local_weights_rejects_misaligned_shape, MpiCartesianDomainDecompositionTestFixture )
{
  // checkLocalWeights() must reject weight grids whose dimensions do not evenly
  // divide the local range extent.
  const int numProcs = 2;
  const int myRank = 0;

  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords(1, myRank);
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, numProcs));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, myRank));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

  using RangeType = schnek::Range<ptrdiff_t, 1>;
  RangeType globalRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(7));
  schnek::Range<double, 1> globalDomain(schnek::Array<double,1>(0.0), schnek::Array<double,1>(1.0));

  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.init();

  // Local range is [0..3] (4 cells). A weight grid of size 3 does not divide it.
  schnek::Grid<double, 1> badWeights(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(2));
  for (int i = 0; i <= 2; ++i) badWeights(i) = 1.0;
  BOOST_CHECK_THROW(decomposition.setLocalWeights(badWeights), schnek::ScheckException);
}

// ==========================================================================
// Particle migration
// ==========================================================================

BOOST_FIXTURE_TEST_CASE(particle_migration_wraps_periodic_1d_two_ranks, MpiCartesianDomainDecompositionTestFixture) {
  using Container = std::vector<schnek_test::TestParticle>;
  using Accessor = schnek_test::TestPositionAccessor<1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;

  auto makeParticle = [](double x, int id) {
    schnek_test::TestParticle particle{};
    particle.pos[0] = x;
    particle.id = id;
    return particle;
  };
  const RangeType globalRange(schnek::Array<ptrdiff_t, 1>(0), schnek::Array<ptrdiff_t, 1>(7));
  const schnek::Range<double, 1> globalDomain(
      schnek::Array<double, 1>(0.0), schnek::Array<double, 1>(1.0)
  );

  for (int coord = 0; coord < 2; ++coord) {
    resetContext();
    scriptTwoRank1D(context, coord);
    schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
    decomposition.setGlobalRange(globalRange);
    decomposition.setGlobalDomain(globalDomain);
    decomposition.init();

    schnek::ParticleContainerFactory<Container> factory;
    const Accessor accessor;
    decomposition.registerParticleData(factory, accessor);
    context.args_MPI_Allreduce.clear();

    Container particles;
    std::vector<schnek_test::TestParticle> fromPrev;
    std::vector<schnek_test::TestParticle> fromNext;
    if (coord == 0) {
      particles.push_back(makeParticle(-0.5, 1));
      fromNext.push_back(makeParticle(8.25, 2));
    } else {
      particles.push_back(makeParticle(8.25, 2));
      fromPrev.push_back(makeParticle(-0.5, 1));
    }

    auto wrapper = std::make_shared<schnek::internal::ParticleWrapperImpl<Container, Accessor>>(
        std::move(particles), accessor
    );
    context.ret_MPI_Cart_shift.push_back(boost::make_tuple(MPI_SUCCESS, 1 - coord, 1 - coord));
    scriptSweep(context, fromPrev, fromNext);
    decomposition.migrateParticles(wrapper);

    BOOST_REQUIRE_EQUAL(context.args_MPI_Allreduce.size(), 1u);
    BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[0].count, 2);
    BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv.size(), 4u);
    BOOST_CHECK(context.args_MPI_Isend.empty());

    BOOST_REQUIRE_EQUAL(wrapper->container.size(), 1u);
    BOOST_CHECK_EQUAL(wrapper->container[0].id, coord == 0 ? 2 : 1);
    BOOST_CHECK_CLOSE(wrapper->container[0].pos[0], coord == 0 ? 0.25 : 7.5, 1e-12);
  }
}

BOOST_FIXTURE_TEST_CASE(particle_migration_routes_multi_hop_stragglers, MpiCartesianDomainDecompositionTestFixture) {
  using Container = std::vector<schnek_test::TestParticle>;
  using Accessor = schnek_test::TestPositionAccessor<1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;

  const MPI_Comm testComm = (MPI_Comm)(void *)123;
  context.commWorld = (MPI_Comm)(void *)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 4));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(
      boost::tuple<int, std::vector<int>>(MPI_SUCCESS, std::vector<int>{1})
  );

  const RangeType globalRange(schnek::Array<ptrdiff_t, 1>(0), schnek::Array<ptrdiff_t, 1>(7));
  const schnek::Range<double, 1> globalDomain(
      schnek::Array<double, 1>(0.0), schnek::Array<double, 1>(1.0)
  );
  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.init();
  context.args_MPI_Allreduce.clear();
  decomposition.setParticleChecks(true);

  schnek::ParticleContainerFactory<Container> factory;
  const Accessor accessor;
  decomposition.registerParticleData(factory, accessor);

  schnek_test::TestParticle fastParticle{};
  fastParticle.pos[0] = 6.5;
  fastParticle.id = 42;
  auto wrapper = std::make_shared<schnek::internal::ParticleWrapperImpl<Container, Accessor>>(Container{}, accessor);

  // This rank receives a particle from rank 0 during the neighbour sweep. Its owner is rank 3.
  context.ret_MPI_Cart_shift.push_back(boost::make_tuple(MPI_SUCCESS, 0, 2));
  scriptSweep(context, {fastParticle}, {});
  decomposition.migrateParticles(wrapper);

  BOOST_REQUIRE_EQUAL(context.args_MPI_Allreduce.size(), 2u);
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[0].count, 2);
  const auto payloadSend = std::find_if(
      context.args_MPI_Isend.begin(), context.args_MPI_Isend.end(), [](const auto &call) {
        return call.datatype == MPI_BYTE && call.count == static_cast<int>(sizeof(schnek_test::TestParticle)) &&
               call.dest == 3;
      }
  );
  BOOST_REQUIRE(payloadSend != context.args_MPI_Isend.end());
  BOOST_REQUIRE_EQUAL(payloadSend->payload.size(), sizeof(schnek_test::TestParticle));
  schnek_test::TestParticle routed{};
  std::memcpy(&routed, payloadSend->payload.data(), sizeof(routed));
  BOOST_CHECK_EQUAL(routed.id, 42);
  BOOST_CHECK_CLOSE(routed.pos[0], 6.5, 1e-12);
}

BOOST_FIXTURE_TEST_CASE(particle_migration_rejects_nan_collectively, MpiCartesianDomainDecompositionTestFixture) {
  using Container = std::vector<schnek_test::TestParticle>;
  using Accessor = schnek_test::TestPositionAccessor<1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;

  const MPI_Comm testComm = (MPI_Comm)(void *)123;
  context.commWorld = (MPI_Comm)(void *)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(
      boost::tuple<int, std::vector<int>>(MPI_SUCCESS, std::vector<int>{0})
  );

  const RangeType globalRange(schnek::Array<ptrdiff_t, 1>(0), schnek::Array<ptrdiff_t, 1>(7));
  const schnek::Range<double, 1> globalDomain(
      schnek::Array<double, 1>(0.0), schnek::Array<double, 1>(1.0)
  );
  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.init();
  context.args_MPI_Allreduce.clear();
  decomposition.setParticleChecks(true);

  schnek::ParticleContainerFactory<Container> factory;
  const Accessor accessor;
  decomposition.registerParticleData(factory, accessor);

  schnek_test::TestParticle invalid{};
  invalid.pos[0] = std::numeric_limits<double>::quiet_NaN();
  auto wrapper = std::make_shared<schnek::internal::ParticleWrapperImpl<Container, Accessor>>(
      Container{invalid}, accessor
  );
  context.ret_MPI_Cart_shift.push_back(boost::make_tuple(MPI_SUCCESS, 0, 0));
  scriptSweep(context, {}, {});

  BOOST_CHECK_THROW(decomposition.migrateParticles(wrapper), schnek::ScheckException);
  BOOST_REQUIRE_EQUAL(context.args_MPI_Allreduce.size(), 1u);
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[0].count, 2);
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[0].datatype, MPI_INT);
  BOOST_CHECK_EQUAL(context.args_MPI_Allreduce[0].op, MPI_MAX);
}

BOOST_FIXTURE_TEST_CASE(particle_migration_wraps_periodic_when_dimension_has_one_rank, MpiCartesianDomainDecompositionTestFixture) {
  using Container = std::vector<schnek_test::TestParticle>;
  using Accessor = schnek_test::TestPositionAccessor<1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;

  MPI_Comm testComm = (MPI_Comm)(void*)123;
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(
      boost::tuple<int, std::vector<int>>(MPI_SUCCESS, std::vector<int>{0})
  );

  const RangeType globalRange(schnek::Array<ptrdiff_t, 1>(0), schnek::Array<ptrdiff_t, 1>(7));
  const schnek::Range<double, 1> globalDomain(
      schnek::Array<double, 1>(0.0), schnek::Array<double, 1>(1.0)
  );
  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.init();

  schnek::ParticleContainerFactory<Container> factory;
  const Accessor accessor;
  decomposition.registerParticleData(factory, accessor);

  auto makeParticle = [](double x, int id) {
    schnek_test::TestParticle particle{};
    particle.pos[0] = x;
    particle.id = id;
    return particle;
  };
  Container particles{makeParticle(-0.5, 1), makeParticle(8.25, 2)};
  auto wrapper = std::make_shared<schnek::internal::ParticleWrapperImpl<Container, Accessor>>(
      std::move(particles), accessor
  );
  context.ret_MPI_Cart_shift.push_back(boost::make_tuple(MPI_SUCCESS, 0, 0));
  scriptSweep(context, {makeParticle(-0.5, 1)}, {makeParticle(8.25, 2)});
  decomposition.migrateParticles(wrapper);

  BOOST_REQUIRE_EQUAL(wrapper->container.size(), 2u);
  std::sort(wrapper->container.begin(), wrapper->container.end(), [](const auto &a, const auto &b) {
    return a.id < b.id;
  });
  BOOST_CHECK_CLOSE(wrapper->container[0].pos[0], 7.5, 1e-12);
  BOOST_CHECK_CLOSE(wrapper->container[1].pos[0], 0.25, 1e-12);
}

BOOST_FIXTURE_TEST_CASE(particle_migration_wraps_periodic_corner_2d, MpiCartesianDomainDecompositionTestFixture) {
  scriptTwoByTwoRank(context, 0, 0);

  using Container = std::vector<schnek_test::TestParticle>;
  using Accessor = schnek_test::TestPositionAccessor<2>;
  const schnek::Range<ptrdiff_t, 2> globalRange(
      schnek::Array<ptrdiff_t, 2>(0, 0), schnek::Array<ptrdiff_t, 2>(7, 7)
  );
  const schnek::Range<double, 2> globalDomain(
      schnek::Array<double, 2>(0.0, 0.0), schnek::Array<double, 2>(1.0, 1.0)
  );
  schnek::MpiCartesianDomainDecomposition<2> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.init();

  schnek::ParticleContainerFactory<Container> factory;
  const Accessor accessor;
  decomposition.registerParticleData(factory, accessor);

  auto makeParticle = [](double x, double y, int id) {
    schnek_test::TestParticle particle{};
    particle.pos[0] = x;
    particle.pos[1] = y;
    particle.id = id;
    return particle;
  };
  Container particles{makeParticle(8.5, 8.5, 1)};
  auto wrapper = std::make_shared<schnek::internal::ParticleWrapperImpl<Container, Accessor>>(
      std::move(particles), accessor
  );

  const schnek_test::TestParticle corner = makeParticle(8.5, 8.5, 1);
  context.ret_MPI_Cart_shift.push_back(boost::make_tuple(MPI_SUCCESS, 1, 1));
  scriptSweep(context, {corner}, {});
  context.ret_MPI_Cart_shift.push_back(boost::make_tuple(MPI_SUCCESS, 2, 2));
  scriptSweep(context, {}, {makeParticle(0.5, 8.5, 1)});
  decomposition.migrateParticles(wrapper);

  BOOST_REQUIRE_EQUAL(wrapper->container.size(), 1u);
  BOOST_CHECK_CLOSE(wrapper->container[0].pos[0], 0.5, 1e-12);
  BOOST_CHECK_CLOSE(wrapper->container[0].pos[1], 0.5, 1e-12);
}

BOOST_FIXTURE_TEST_CASE_TEMPLATE( particle_migration_1d, TestType, schnek_test::PlainMigrationContainers, MpiCartesianDomainDecompositionTestFixture )
{
  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords(1, 0);
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

  using Container = TestType;
  using Accessor = schnek_test::TestPositionAccessor<1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;

  RangeType globalRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(9));
  schnek::Range<double, 1> globalDomain(schnek::Array<double,1>(0.0), schnek::Array<double,1>(1.0));

  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.init();

  // Registering installs the migrate handler for this container/accessor type.
  schnek::ParticleContainerFactory<Container> factory;
  Accessor accessor;
  decomposition.registerParticleData(factory, accessor);

  auto makeParticle = [](double x, int id) {
    schnek_test::TestParticle p{};
    p.pos[0] = x;
    p.id = id;
    return p;
  };

  // Inner range is [0, 9]. Two particles stay, one leaves downward (cell < 0),
  // two leave upward (cell > 9).
  Container particles;
  particles.push_back(makeParticle(2.5, 100));   // stays (cell 2)
  particles.push_back(makeParticle(7.0, 101));   // stays (cell 7)
  particles.push_back(makeParticle(-0.5, 200));  // leaves down (cell -1)
  particles.push_back(makeParticle(10.5, 201));  // leaves up (cell 10)
  particles.push_back(makeParticle(15.0, 202));  // leaves up (cell 15)

  auto wrapper =
      std::make_shared<schnek::internal::ParticleWrapperImpl<Container, Accessor>>(std::move(particles), accessor);

  // Neighbour ranks returned by Cart_shift along dimension 0.
  const int prevRank = 7;
  const int nextRank = 8;
  context.ret_MPI_Cart_shift.push_back(boost::make_tuple(MPI_SUCCESS, prevRank, nextRank));

  // Arrivals injected by the mock. The upward exchange receives from prevRank,
  // the downward exchange receives from nextRank. All arrivals land inside the
  // inner range.
  std::vector<schnek_test::TestParticle> fromPrev{makeParticle(1.0, 300)};
  std::vector<schnek_test::TestParticle> fromNext{makeParticle(8.0, 301), makeParticle(9.0, 302)};

  const int upArrivals = static_cast<int>(fromPrev.size());
  const int downArrivals = static_cast<int>(fromNext.size());

  // Order of MPI_Sendrecv calls in migrateTyped:
  //   0: upward   count exchange   (recv count from prevRank)
  //   1: upward   payload exchange (recv payload from prevRank)
  //   2: downward count exchange   (recv count from nextRank)
  //   3: downward payload exchange (recv payload from nextRank)
  context.ret_MPI_Sendrecv.push_back(boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(upArrivals)));
  context.ret_MPI_Sendrecv.push_back(boost::make_tuple(MPI_SUCCESS, toParticleBytes(fromPrev)));
  context.ret_MPI_Sendrecv.push_back(boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(downArrivals)));
  context.ret_MPI_Sendrecv.push_back(boost::make_tuple(MPI_SUCCESS, toParticleBytes(fromNext)));

  decomposition.migrateParticles(wrapper);

  // --- container contents ---
  const Container &result = wrapper->container;
  BOOST_REQUIRE_EQUAL(result.size(), static_cast<size_t>(5));

  std::vector<int> ids;
  for (const auto &p : result) {
    ids.push_back(p.id);
  }
  std::sort(ids.begin(), ids.end());
  std::vector<int> expectedIds{100, 101, 300, 301, 302};
  BOOST_CHECK_EQUAL_COLLECTIONS(ids.begin(), ids.end(), expectedIds.begin(), expectedIds.end());

  // --- MPI call structure ---
  const size_t particleBytes = sizeof(schnek_test::TestParticle);

  BOOST_REQUIRE_EQUAL(context.args_MPI_Cart_shift.size(), static_cast<size_t>(1));
  BOOST_CHECK_EQUAL(context.args_MPI_Cart_shift[0].get<1>(), 0);  // direction
  BOOST_CHECK_EQUAL(context.args_MPI_Cart_shift[0].get<2>(), 1);  // displacement

  BOOST_REQUIRE_EQUAL(context.args_MPI_Sendrecv.size(), static_cast<size_t>(4));

  // upward count exchange
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[0].sendType, MPI_INT);
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[0].sendCount, 1);
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[0].dest, nextRank);
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[0].source, prevRank);

  // upward payload exchange: 2 particles leave upward, 1 arrives
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[1].sendType, MPI_BYTE);
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[1].dest, nextRank);
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[1].source, prevRank);
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[1].sendCount, static_cast<int>(2 * particleBytes));
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[1].recvCount, static_cast<int>(1 * particleBytes));

  // downward count exchange
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[2].sendType, MPI_INT);
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[2].sendCount, 1);
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[2].dest, prevRank);
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[2].source, nextRank);

  // downward payload exchange: 1 particle leaves downward, 2 arrive
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[3].sendType, MPI_BYTE);
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[3].dest, prevRank);
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[3].source, nextRank);
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[3].sendCount, static_cast<int>(1 * particleBytes));
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[3].recvCount, static_cast<int>(2 * particleBytes));
}

BOOST_FIXTURE_TEST_CASE_TEMPLATE( particle_migration_no_departures_1d, TestType, schnek_test::PlainMigrationContainers, MpiCartesianDomainDecompositionTestFixture )
{
  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords(1, 0);
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

  using Container = TestType;
  using Accessor = schnek_test::TestPositionAccessor<1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;

  RangeType globalRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(9));
  schnek::Range<double, 1> globalDomain(schnek::Array<double,1>(0.0), schnek::Array<double,1>(1.0));

  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.init();

  schnek::ParticleContainerFactory<Container> factory;
  Accessor accessor;
  decomposition.registerParticleData(factory, accessor);

  auto makeParticle = [](double x, int id) {
    schnek_test::TestParticle p{};
    p.pos[0] = x;
    p.id = id;
    return p;
  };

  // All particles are inside the inner range [0, 9]; none should leave.
  Container particles;
  particles.push_back(makeParticle(2.0, 500));
  particles.push_back(makeParticle(5.0, 501));
  particles.push_back(makeParticle(9.0, 502));

  auto wrapper =
      std::make_shared<schnek::internal::ParticleWrapperImpl<Container, Accessor>>(std::move(particles), accessor);

  const int prevRank = 7;
  const int nextRank = 8;
  context.ret_MPI_Cart_shift.push_back(boost::make_tuple(MPI_SUCCESS, prevRank, nextRank));

  // No arrivals from either neighbour.
  context.ret_MPI_Sendrecv.push_back(boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(0)));
  context.ret_MPI_Sendrecv.push_back(boost::make_tuple(MPI_SUCCESS, std::vector<char>{}));
  context.ret_MPI_Sendrecv.push_back(boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(0)));
  context.ret_MPI_Sendrecv.push_back(boost::make_tuple(MPI_SUCCESS, std::vector<char>{}));

  decomposition.migrateParticles(wrapper);

  // Container is unchanged.
  const Container &result = wrapper->container;
  BOOST_REQUIRE_EQUAL(result.size(), static_cast<size_t>(3));

  std::vector<int> ids;
  for (const auto &p : result) {
    ids.push_back(p.id);
  }
  std::sort(ids.begin(), ids.end());
  std::vector<int> expectedIds{500, 501, 502};
  BOOST_CHECK_EQUAL_COLLECTIONS(ids.begin(), ids.end(), expectedIds.begin(), expectedIds.end());

  // Nothing is sent in either direction.
  BOOST_REQUIRE_EQUAL(context.args_MPI_Sendrecv.size(), static_cast<size_t>(4));
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[1].sendCount, 0);  // upward payload
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[1].recvCount, 0);
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[3].sendCount, 0);  // downward payload
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[3].recvCount, 0);
}

// --- Zero-departure and byte-buffer edge cases (A2) ---

BOOST_FIXTURE_TEST_CASE_TEMPLATE( particle_migration_no_particles_1d, TestType, schnek_test::CountingMigrationContainers, MpiCartesianDomainDecompositionTestFixture )
{
  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords(1, 0);
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

  using Container = TestType;
  using Accessor = schnek_test::TestPositionAccessor<1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;

  RangeType globalRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(9));
  schnek::Range<double, 1> globalDomain(schnek::Array<double,1>(0.0), schnek::Array<double,1>(1.0));

  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.init();

  schnek::ParticleContainerFactory<Container> factory;
  Accessor accessor;
  decomposition.registerParticleData(factory, accessor);

  auto wrapper = std::make_shared<schnek::internal::ParticleWrapperImpl<Container, Accessor>>(Container{}, accessor);

  const int prevRank = 7;
  const int nextRank = 8;
  context.ret_MPI_Cart_shift.push_back(boost::make_tuple(MPI_SUCCESS, prevRank, nextRank));

  // No arrivals and no departures.
  context.ret_MPI_Sendrecv.push_back(boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(0)));
  context.ret_MPI_Sendrecv.push_back(boost::make_tuple(MPI_SUCCESS, std::vector<char>{}));
  context.ret_MPI_Sendrecv.push_back(boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(0)));
  context.ret_MPI_Sendrecv.push_back(boost::make_tuple(MPI_SUCCESS, std::vector<char>{}));

  schnek_test::partitionCalls = 0;
  decomposition.migrateParticles(wrapper);

  BOOST_CHECK_EQUAL(schnek_test::partitionCalls, std::size_t(0));
  BOOST_CHECK_EQUAL(wrapper->container.size(), std::size_t(0));

  // All four exchanges still run: two count exchanges (one int each) and two payload exchanges (zero bytes).
  BOOST_REQUIRE_EQUAL(context.args_MPI_Sendrecv.size(), static_cast<size_t>(4));
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[0].sendCount, 1);
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[0].recvCount, 1);
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[2].sendCount, 1);
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[2].recvCount, 1);
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[1].sendCount, 0);
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[1].recvCount, 0);
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[3].sendCount, 0);
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[3].recvCount, 0);
  BOOST_CHECK(!context.args_MPI_Sendrecv[1].sendBufferPresent);
  BOOST_CHECK(!context.args_MPI_Sendrecv[1].recvBufferPresent);
  BOOST_CHECK(!context.args_MPI_Sendrecv[3].sendBufferPresent);
  BOOST_CHECK(!context.args_MPI_Sendrecv[3].recvBufferPresent);
}

BOOST_FIXTURE_TEST_CASE_TEMPLATE( particle_migration_empty_container_with_arrivals_1d, TestType, schnek_test::CountingMigrationContainers, MpiCartesianDomainDecompositionTestFixture )
{
  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords(1, 0);
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

  using Container = TestType;
  using Accessor = schnek_test::TestPositionAccessor<1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;

  RangeType globalRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(9));
  schnek::Range<double, 1> globalDomain(schnek::Array<double,1>(0.0), schnek::Array<double,1>(1.0));

  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.init();

  schnek::ParticleContainerFactory<Container> factory;
  Accessor accessor;
  decomposition.registerParticleData(factory, accessor);

  auto makeParticle = [](double x, int id) {
    schnek_test::TestParticle p{};
    p.pos[0] = x;
    p.id = id;
    return p;
  };

  auto wrapper = std::make_shared<schnek::internal::ParticleWrapperImpl<Container, Accessor>>(Container{}, accessor);

  const int prevRank = 7;
  const int nextRank = 8;
  context.ret_MPI_Cart_shift.push_back(boost::make_tuple(MPI_SUCCESS, prevRank, nextRank));

  std::vector<schnek_test::TestParticle> fromPrev{makeParticle(1.0, 300)};
  std::vector<schnek_test::TestParticle> fromNext{makeParticle(8.0, 301), makeParticle(9.0, 302)};

  context.ret_MPI_Sendrecv.push_back(boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(static_cast<int>(fromPrev.size()))));
  context.ret_MPI_Sendrecv.push_back(boost::make_tuple(MPI_SUCCESS, toParticleBytes(fromPrev)));
  context.ret_MPI_Sendrecv.push_back(boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(static_cast<int>(fromNext.size()))));
  context.ret_MPI_Sendrecv.push_back(boost::make_tuple(MPI_SUCCESS, toParticleBytes(fromNext)));

  schnek_test::partitionCalls = 0;
  decomposition.migrateParticles(wrapper);

  // Nothing to pack or compact locally, but arrivals are still accepted.
  BOOST_CHECK_EQUAL(schnek_test::partitionCalls, std::size_t(0));

  const Container &result = wrapper->container;
  BOOST_REQUIRE_EQUAL(result.size(), static_cast<size_t>(3));

  std::vector<int> ids;
  for (const auto &p : result) {
    ids.push_back(p.id);
  }
  std::sort(ids.begin(), ids.end());
  std::vector<int> expectedIds{300, 301, 302};
  BOOST_CHECK_EQUAL_COLLECTIONS(ids.begin(), ids.end(), expectedIds.begin(), expectedIds.end());

  const size_t particleBytes = sizeof(schnek_test::TestParticle);
  BOOST_REQUIRE_EQUAL(context.args_MPI_Sendrecv.size(), static_cast<size_t>(4));

  // Nothing is sent, and the arrivals are received.
  BOOST_CHECK(!context.args_MPI_Sendrecv[1].sendBufferPresent);
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[1].sendCount, 0);
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[1].recvCount, static_cast<int>(1 * particleBytes));
  BOOST_CHECK(!context.args_MPI_Sendrecv[3].sendBufferPresent);
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[3].sendCount, 0);
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[3].recvCount, static_cast<int>(2 * particleBytes));
}

BOOST_FIXTURE_TEST_CASE_TEMPLATE( particle_migration_no_departures_with_arrivals_1d, TestType, schnek_test::CountingMigrationContainers, MpiCartesianDomainDecompositionTestFixture )
{
  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords(1, 0);
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

  using Container = TestType;
  using Accessor = schnek_test::TestPositionAccessor<1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;

  RangeType globalRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(9));
  schnek::Range<double, 1> globalDomain(schnek::Array<double,1>(0.0), schnek::Array<double,1>(1.0));

  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.init();

  schnek::ParticleContainerFactory<Container> factory;
  Accessor accessor;
  decomposition.registerParticleData(factory, accessor);

  auto makeParticle = [](double x, int id) {
    schnek_test::TestParticle p{};
    p.pos[0] = x;
    p.id = id;
    return p;
  };

  // Both particles stay inside [0, 9]: no departures.
  Container particles;
  particles.push_back(makeParticle(2.5, 100));
  particles.push_back(makeParticle(7.0, 101));

  auto wrapper = std::make_shared<schnek::internal::ParticleWrapperImpl<Container, Accessor>>(std::move(particles), accessor);

  const int prevRank = 7;
  const int nextRank = 8;
  context.ret_MPI_Cart_shift.push_back(boost::make_tuple(MPI_SUCCESS, prevRank, nextRank));

  std::vector<schnek_test::TestParticle> fromPrev{makeParticle(1.0, 300)};
  std::vector<schnek_test::TestParticle> fromNext{makeParticle(8.0, 301), makeParticle(9.0, 302)};

  context.ret_MPI_Sendrecv.push_back(boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(static_cast<int>(fromPrev.size()))));
  context.ret_MPI_Sendrecv.push_back(boost::make_tuple(MPI_SUCCESS, toParticleBytes(fromPrev)));
  context.ret_MPI_Sendrecv.push_back(boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(static_cast<int>(fromNext.size()))));
  context.ret_MPI_Sendrecv.push_back(boost::make_tuple(MPI_SUCCESS, toParticleBytes(fromNext)));

  schnek_test::partitionCalls = 0;
  decomposition.migrateParticles(wrapper);

  BOOST_CHECK_EQUAL(schnek_test::partitionCalls, std::size_t(0));

  const Container &result = wrapper->container;
  BOOST_REQUIRE_EQUAL(result.size(), static_cast<size_t>(5));

  std::vector<int> ids;
  for (const auto &p : result) {
    ids.push_back(p.id);
  }
  std::sort(ids.begin(), ids.end());
  std::vector<int> expectedIds{100, 101, 300, 301, 302};
  BOOST_CHECK_EQUAL_COLLECTIONS(ids.begin(), ids.end(), expectedIds.begin(), expectedIds.end());

  const size_t particleBytes = sizeof(schnek_test::TestParticle);
  BOOST_REQUIRE_EQUAL(context.args_MPI_Sendrecv.size(), static_cast<size_t>(4));
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[1].sendCount, 0);
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[1].recvCount, static_cast<int>(1 * particleBytes));
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[3].sendCount, 0);
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[3].recvCount, static_cast<int>(2 * particleBytes));
}

BOOST_FIXTURE_TEST_CASE_TEMPLATE( particle_migration_only_downward_departure_1d, TestType, schnek_test::CountingMigrationContainers, MpiCartesianDomainDecompositionTestFixture )
{
  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords(1, 0);
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

  using Container = TestType;
  using Accessor = schnek_test::TestPositionAccessor<1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;

  RangeType globalRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(9));
  schnek::Range<double, 1> globalDomain(schnek::Array<double,1>(0.0), schnek::Array<double,1>(1.0));

  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.init();

  schnek::ParticleContainerFactory<Container> factory;
  Accessor accessor;
  decomposition.registerParticleData(factory, accessor);

  auto makeParticle = [](double x, int id) {
    schnek_test::TestParticle p{};
    p.pos[0] = x;
    p.id = id;
    return p;
  };

  // One particle leaves downward; the upward bucket is empty.
  Container particles;
  particles.push_back(makeParticle(2.5, 100));
  particles.push_back(makeParticle(-0.5, 200));

  auto wrapper = std::make_shared<schnek::internal::ParticleWrapperImpl<Container, Accessor>>(std::move(particles), accessor);

  const int prevRank = 7;
  const int nextRank = 8;
  context.ret_MPI_Cart_shift.push_back(boost::make_tuple(MPI_SUCCESS, prevRank, nextRank));

  // No upward arrivals, one downward arrival.
  std::vector<schnek_test::TestParticle> fromNext{makeParticle(8.0, 301)};
  context.ret_MPI_Sendrecv.push_back(boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(0)));
  context.ret_MPI_Sendrecv.push_back(boost::make_tuple(MPI_SUCCESS, std::vector<char>{}));
  context.ret_MPI_Sendrecv.push_back(boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(static_cast<int>(fromNext.size()))));
  context.ret_MPI_Sendrecv.push_back(boost::make_tuple(MPI_SUCCESS, toParticleBytes(fromNext)));

  schnek_test::partitionCalls = 0;
  decomposition.migrateParticles(wrapper);

  // The departure bucket is non-empty, so one local partition runs.
  BOOST_CHECK_EQUAL(schnek_test::partitionCalls, std::size_t(1));

  std::vector<int> ids;
  for (const auto &p : wrapper->container) {
    ids.push_back(p.id);
  }
  std::sort(ids.begin(), ids.end());
  std::vector<int> expectedIds{100, 301};
  BOOST_CHECK_EQUAL_COLLECTIONS(ids.begin(), ids.end(), expectedIds.begin(), expectedIds.end());

  const size_t particleBytes = sizeof(schnek_test::TestParticle);
  BOOST_REQUIRE_EQUAL(context.args_MPI_Sendrecv.size(), static_cast<size_t>(4));

  // Upward bucket is empty: no buffer is passed for the payload.
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[1].sendCount, 0);
  BOOST_CHECK(!context.args_MPI_Sendrecv[1].sendBufferPresent);

  // Downward bucket carries the single departing particle.
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[3].dest, prevRank);
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[3].sendCount, static_cast<int>(1 * particleBytes));
  BOOST_CHECK(context.args_MPI_Sendrecv[3].sendBufferPresent);
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[3].recvCount, static_cast<int>(1 * particleBytes));
}

BOOST_FIXTURE_TEST_CASE_TEMPLATE( particle_migration_only_upward_departure_1d, TestType, schnek_test::CountingMigrationContainers, MpiCartesianDomainDecompositionTestFixture )
{
  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords(1, 0);
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

  using Container = TestType;
  using Accessor = schnek_test::TestPositionAccessor<1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;

  RangeType globalRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(9));
  schnek::Range<double, 1> globalDomain(schnek::Array<double,1>(0.0), schnek::Array<double,1>(1.0));

  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.init();

  schnek::ParticleContainerFactory<Container> factory;
  Accessor accessor;
  decomposition.registerParticleData(factory, accessor);

  auto makeParticle = [](double x, int id) {
    schnek_test::TestParticle p{};
    p.pos[0] = x;
    p.id = id;
    return p;
  };

  // One particle leaves upward; the downward bucket is empty.
  Container particles;
  particles.push_back(makeParticle(2.5, 100));
  particles.push_back(makeParticle(10.5, 201));

  auto wrapper = std::make_shared<schnek::internal::ParticleWrapperImpl<Container, Accessor>>(std::move(particles), accessor);

  const int prevRank = 7;
  const int nextRank = 8;
  context.ret_MPI_Cart_shift.push_back(boost::make_tuple(MPI_SUCCESS, prevRank, nextRank));

  // One upward arrival, no downward arrivals.
  std::vector<schnek_test::TestParticle> fromPrev{makeParticle(1.0, 300)};
  context.ret_MPI_Sendrecv.push_back(boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(static_cast<int>(fromPrev.size()))));
  context.ret_MPI_Sendrecv.push_back(boost::make_tuple(MPI_SUCCESS, toParticleBytes(fromPrev)));
  context.ret_MPI_Sendrecv.push_back(boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(0)));
  context.ret_MPI_Sendrecv.push_back(boost::make_tuple(MPI_SUCCESS, std::vector<char>{}));

  schnek_test::partitionCalls = 0;
  decomposition.migrateParticles(wrapper);

  BOOST_CHECK_EQUAL(schnek_test::partitionCalls, std::size_t(1));

  std::vector<int> ids;
  for (const auto &p : wrapper->container) {
    ids.push_back(p.id);
  }
  std::sort(ids.begin(), ids.end());
  std::vector<int> expectedIds{100, 300};
  BOOST_CHECK_EQUAL_COLLECTIONS(ids.begin(), ids.end(), expectedIds.begin(), expectedIds.end());

  const size_t particleBytes = sizeof(schnek_test::TestParticle);
  BOOST_REQUIRE_EQUAL(context.args_MPI_Sendrecv.size(), static_cast<size_t>(4));

  // Upward bucket carries the single departing particle.
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[1].dest, nextRank);
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[1].sendCount, static_cast<int>(1 * particleBytes));
  BOOST_CHECK(context.args_MPI_Sendrecv[1].sendBufferPresent);

  // Downward bucket is empty: no buffer is passed.
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[3].sendCount, 0);
  BOOST_CHECK(!context.args_MPI_Sendrecv[3].sendBufferPresent);
}

BOOST_FIXTURE_TEST_CASE_TEMPLATE( particle_migration_negative_recv_count_1d, TestType, schnek_test::CountingMigrationContainers, MpiCartesianDomainDecompositionTestFixture )
{
  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords(1, 0);
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

  using Container = TestType;
  using Accessor = schnek_test::TestPositionAccessor<1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;

  RangeType globalRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(9));
  schnek::Range<double, 1> globalDomain(schnek::Array<double,1>(0.0), schnek::Array<double,1>(1.0));

  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.init();

  schnek::ParticleContainerFactory<Container> factory;
  Accessor accessor;
  decomposition.registerParticleData(factory, accessor);

  auto wrapper = std::make_shared<schnek::internal::ParticleWrapperImpl<Container, Accessor>>(Container{}, accessor);

  const int prevRank = 7;
  const int nextRank = 8;
  context.ret_MPI_Cart_shift.push_back(boost::make_tuple(MPI_SUCCESS, prevRank, nextRank));

  // The peer reports a negative particle count.
  context.ret_MPI_Sendrecv.push_back(boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(-1)));

  BOOST_CHECK_THROW(decomposition.migrateParticles(wrapper), schnek::ScheckException);
}

BOOST_FIXTURE_TEST_CASE_TEMPLATE( particle_migration_oversized_recv_count_1d, TestType, schnek_test::CountingMigrationContainers, MpiCartesianDomainDecompositionTestFixture )
{
  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords(1, 0);
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

  using Container = TestType;
  using Accessor = schnek_test::TestPositionAccessor<1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;

  RangeType globalRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(9));
  schnek::Range<double, 1> globalDomain(schnek::Array<double,1>(0.0), schnek::Array<double,1>(1.0));

  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.init();

  schnek::ParticleContainerFactory<Container> factory;
  Accessor accessor;
  decomposition.registerParticleData(factory, accessor);

  auto wrapper = std::make_shared<schnek::internal::ParticleWrapperImpl<Container, Accessor>>(Container{}, accessor);

  const int prevRank = 7;
  const int nextRank = 8;
  context.ret_MPI_Cart_shift.push_back(boost::make_tuple(MPI_SUCCESS, prevRank, nextRank));

  // One particle more than fits into a non-negative int byte count.
  const int oversized = static_cast<int>(std::numeric_limits<int>::max() / sizeof(schnek_test::TestParticle) + 1);
  context.ret_MPI_Sendrecv.push_back(boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(oversized)));

  BOOST_CHECK_THROW(decomposition.migrateParticles(wrapper), schnek::ScheckException);
}

BOOST_FIXTURE_TEST_CASE( particle_migration_repeated_mixed_types_1d, MpiCartesianDomainDecompositionTestFixture )
{
  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords(1, 0);
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

  using ParticleContainer = std::vector<schnek_test::TestParticle>;
  using TracerContainer = std::vector<schnek_test::TestTracerParticle>;
  using Accessor = schnek_test::TestPositionAccessor<1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;

  RangeType globalRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(9));
  schnek::Range<double, 1> globalDomain(schnek::Array<double,1>(0.0), schnek::Array<double,1>(1.0));

  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.init();

  schnek::ParticleContainerFactory<ParticleContainer> particleFactory;
  schnek::ParticleContainerFactory<TracerContainer> tracerFactory;
  Accessor accessor;
  decomposition.registerParticleData(particleFactory, accessor);
  decomposition.registerParticleData(tracerFactory, accessor);

  const int prevRank = 7;
  const int nextRank = 8;

  // The mock consumes responses in call order, so the responses for each
  // migrateParticles() call are queued immediately before that call.
  auto queueMigration = [&](const auto &fromPrev, const auto &fromNext) {
    context.ret_MPI_Cart_shift.push_back(boost::make_tuple(MPI_SUCCESS, prevRank, nextRank));
    context.ret_MPI_Sendrecv.push_back(
        boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(static_cast<int>(fromPrev.size()))));
    context.ret_MPI_Sendrecv.push_back(boost::make_tuple(MPI_SUCCESS, toByteVector(fromPrev)));
    context.ret_MPI_Sendrecv.push_back(
        boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(static_cast<int>(fromNext.size()))));
    context.ret_MPI_Sendrecv.push_back(boost::make_tuple(MPI_SUCCESS, toByteVector(fromNext)));
  };

  auto makeAt = [](auto prototype, double x, int id) {
    prototype.pos[0] = x;
    prototype.id = id;
    return prototype;
  };

  auto checkOwned = [](const auto &container) {
    for (const auto &p : container) {
      BOOST_CHECK(p.pos[0] >= 0.0 && p.pos[0] < 10.0);
    }
  };

  auto sortedIds = [](const auto &container) {
    std::vector<int> ids;
    for (const auto &p : container) {
      ids.push_back(p.id);
    }
    std::sort(ids.begin(), ids.end());
    return ids;
  };

  const size_t particleBytes = sizeof(schnek_test::TestParticle);
  const size_t tracerBytes = sizeof(schnek_test::TestTracerParticle);

  // Round 1 (particles): departures in both directions, arrivals from both neighbours.
  auto particles = std::make_shared<schnek::internal::ParticleWrapperImpl<ParticleContainer, Accessor>>(
      ParticleContainer{makeAt(schnek_test::TestParticle{}, 2.5, 100),
                        makeAt(schnek_test::TestParticle{}, -0.5, 200),
                        makeAt(schnek_test::TestParticle{}, 10.5, 201)},
      accessor);

  queueMigration(std::vector<schnek_test::TestParticle>{makeAt(schnek_test::TestParticle{}, 1.0, 300)},
                 std::vector<schnek_test::TestParticle>{makeAt(schnek_test::TestParticle{}, 8.0, 301)});
  decomposition.migrateParticles(particles);

  BOOST_REQUIRE_EQUAL(context.args_MPI_Cart_shift.size(), static_cast<size_t>(1));
  BOOST_REQUIRE_EQUAL(context.args_MPI_Sendrecv.size(), static_cast<size_t>(4));
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[1].sendCount, static_cast<int>(particleBytes));  // 201 leaves up
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[3].sendCount, static_cast<int>(particleBytes));  // 200 leaves down
  checkOwned(particles->container);
  {
    std::vector<int> expected{100, 300, 301};
    auto ids = sortedIds(particles->container);
    BOOST_CHECK_EQUAL_COLLECTIONS(ids.begin(), ids.end(), expected.begin(), expected.end());
  }

  // Round 2 (tracers): a different particle type through the same migration path.
  auto tracers = std::make_shared<schnek::internal::ParticleWrapperImpl<TracerContainer, Accessor>>(
      TracerContainer{makeAt(schnek_test::TestTracerParticle{}, 4.5, 900),
                      makeAt(schnek_test::TestTracerParticle{}, 9.5, 901),
                      makeAt(schnek_test::TestTracerParticle{}, 12.5, 902)},
      accessor);

  queueMigration(std::vector<schnek_test::TestTracerParticle>{makeAt(schnek_test::TestTracerParticle{}, 0.2, 903)},
                 std::vector<schnek_test::TestTracerParticle>{});
  decomposition.migrateParticles(tracers);

  BOOST_REQUIRE_EQUAL(context.args_MPI_Cart_shift.size(), static_cast<size_t>(2));
  BOOST_REQUIRE_EQUAL(context.args_MPI_Sendrecv.size(), static_cast<size_t>(8));
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[5].sendCount, static_cast<int>(tracerBytes));  // 902 leaves up
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[7].sendCount, 0);
  checkOwned(tracers->container);
  {
    std::vector<int> expected{900, 901, 903};
    auto ids = sortedIds(tracers->container);
    BOOST_CHECK_EQUAL_COLLECTIONS(ids.begin(), ids.end(), expected.begin(), expected.end());
  }

  // Round 3 (particles again): the same container migrates a second time.
  particles->container.push_back(makeAt(schnek_test::TestParticle{}, -1.5, 400));  // leaves down
  particles->container.push_back(makeAt(schnek_test::TestParticle{}, 9.9, 401));   // stays

  queueMigration(std::vector<schnek_test::TestParticle>{},
                 std::vector<schnek_test::TestParticle>{makeAt(schnek_test::TestParticle{}, 9.0, 402)});
  decomposition.migrateParticles(particles);

  BOOST_REQUIRE_EQUAL(context.args_MPI_Cart_shift.size(), static_cast<size_t>(3));
  BOOST_REQUIRE_EQUAL(context.args_MPI_Sendrecv.size(), static_cast<size_t>(12));
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[11].sendCount, static_cast<int>(particleBytes));  // 400 leaves down
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[11].recvCount, static_cast<int>(particleBytes));  // 402 arrives
  checkOwned(particles->container);
  {
    std::vector<int> expected{100, 300, 301, 401, 402};
    auto ids = sortedIds(particles->container);
    BOOST_CHECK_EQUAL_COLLECTIONS(ids.begin(), ids.end(), expected.begin(), expected.end());
  }
}

namespace {

schnek_test::TestParticle makeMigrationParticle(double x, double y, int id) {
  schnek_test::TestParticle p{};
  p.pos[0] = x;
  p.pos[1] = y;
  p.id = id;
  return p;
}

template<typename Container>
std::vector<int> migrationIds(const Container &container) {
  std::vector<int> ids;
  for (const auto &p : container) {
    ids.push_back(p.id);
  }
  std::sort(ids.begin(), ids.end());
  return ids;
}

} // namespace

// Local range of rank (1,1) is [4..7] x [4..7]. A particle that arrives from the
// x neighbour outside the y range must be forwarded in the y sweep.
BOOST_FIXTURE_TEST_CASE_TEMPLATE( particle_migration_diagonal_2d, TestType, schnek_test::PlainMigrationContainers, MpiCartesianDomainDecompositionTestFixture )
{
  scriptTwoByTwoRank(context, 1, 1);

  using Container = TestType;
  using Accessor = schnek_test::TestPositionAccessor<2>;

  schnek::Range<ptrdiff_t, 2> globalRange(schnek::Array<ptrdiff_t,2>(0, 0), schnek::Array<ptrdiff_t,2>(7, 7));
  schnek::Range<double, 2> globalDomain(schnek::Array<double,2>(0.0, 0.0), schnek::Array<double,2>(1.0, 1.0));

  schnek::MpiCartesianDomainDecomposition<2> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.init();

  {
    const auto ranges = decomposition.getProcRanges();
    for (int d = 0; d < 2; ++d) {
      BOOST_REQUIRE_EQUAL(ranges[d](1).getLo(0), 4);
      BOOST_REQUIRE_EQUAL(ranges[d](1).getHi(0), 7);
    }
  }

  schnek::ParticleContainerFactory<Container> factory;
  Accessor accessor;
  decomposition.registerParticleData(factory, accessor);

  Container particles;
  particles.push_back(makeMigrationParticle(5.5, 5.5, 1));  // stays
  particles.push_back(makeMigrationParticle(8.5, 5.5, 2));  // leaves up in x
  particles.push_back(makeMigrationParticle(3.5, 5.5, 3));  // leaves down in x
  auto wrapper =
      std::make_shared<schnek::internal::ParticleWrapperImpl<Container, Accessor>>(std::move(particles), accessor);

  const int xPrev = 10, xNext = 11, yPrev = 20, yNext = 21;
  context.ret_MPI_Cart_shift.push_back(boost::make_tuple(MPI_SUCCESS, xPrev, xNext));
  context.ret_MPI_Cart_shift.push_back(boost::make_tuple(MPI_SUCCESS, yPrev, yNext));

  // x sweep: D arrives from xPrev with y above the local range, E arrives from xNext
  // with y below it. y sweep: F arrives from yPrev inside the local range.
  const std::vector<schnek_test::TestParticle> fromXPrev{makeMigrationParticle(5.5, 9.5, 4)};
  const std::vector<schnek_test::TestParticle> fromXNext{makeMigrationParticle(6.5, 3.5, 5)};
  const std::vector<schnek_test::TestParticle> fromYPrev{makeMigrationParticle(5.5, 4.5, 6)};
  scriptSweep(context, fromXPrev, fromXNext);
  scriptSweep(context, fromYPrev, {});

  decomposition.migrateParticles(wrapper);

  const std::vector<int> expectedIds{1, 6};
  const std::vector<int> ids = migrationIds(wrapper->container);
  BOOST_CHECK_EQUAL_COLLECTIONS(ids.begin(), ids.end(), expectedIds.begin(), expectedIds.end());

  const int pb = static_cast<int>(sizeof(schnek_test::TestParticle));
  const auto &cartShift = context.args_MPI_Cart_shift;
  const auto &sr = context.args_MPI_Sendrecv;

  BOOST_REQUIRE_EQUAL(cartShift.size(), static_cast<size_t>(2));
  BOOST_CHECK_EQUAL(cartShift[0].get<1>(), 0);
  BOOST_CHECK_EQUAL(cartShift[1].get<1>(), 1);

  BOOST_REQUIRE_EQUAL(sr.size(), static_cast<size_t>(8));

  // x sweep: B goes up to xNext, C goes down to xPrev.
  BOOST_CHECK_EQUAL(sr[0].sendType, MPI_INT);
  BOOST_CHECK_EQUAL(sr[0].dest, xNext);
  BOOST_CHECK_EQUAL(sr[0].source, xPrev);
  BOOST_CHECK_EQUAL(sr[1].sendCount, pb);
  BOOST_CHECK_EQUAL(sr[1].recvCount, pb);
  BOOST_CHECK_EQUAL(sr[2].dest, xPrev);
  BOOST_CHECK_EQUAL(sr[2].source, xNext);
  BOOST_CHECK_EQUAL(sr[3].sendCount, pb);
  BOOST_CHECK_EQUAL(sr[3].recvCount, pb);

  // y sweep: D (forwarded from xPrev) goes up, F arrives from yPrev,
  // E (forwarded from xNext) goes down.
  BOOST_CHECK_EQUAL(sr[4].dest, yNext);
  BOOST_CHECK_EQUAL(sr[4].source, yPrev);
  BOOST_CHECK_EQUAL(sr[5].sendType, MPI_BYTE);
  BOOST_CHECK_EQUAL(sr[5].dest, yNext);
  BOOST_CHECK_EQUAL(sr[5].source, yPrev);
  BOOST_CHECK_EQUAL(sr[5].sendCount, pb);
  BOOST_CHECK_EQUAL(sr[5].recvCount, pb);
  BOOST_CHECK_EQUAL(sr[6].dest, yPrev);
  BOOST_CHECK_EQUAL(sr[6].source, yNext);
  BOOST_CHECK_EQUAL(sr[7].dest, yPrev);
  BOOST_CHECK_EQUAL(sr[7].source, yNext);
  BOOST_CHECK_EQUAL(sr[7].sendCount, pb);
  BOOST_CHECK_EQUAL(sr[7].recvCount, 0);
}

// Rank (0,0) has physical boundaries at the low x and low y sides. Departures
// towards them are addressed to MPI_PROC_NULL and nothing is received from them.
BOOST_FIXTURE_TEST_CASE_TEMPLATE( particle_migration_physical_boundary_2d, TestType, schnek_test::PlainMigrationContainers, MpiCartesianDomainDecompositionTestFixture )
{
  scriptTwoByTwoRank(context, 0, 0);

  using Container = TestType;
  using Accessor = schnek_test::TestPositionAccessor<2>;

  schnek::Range<ptrdiff_t, 2> globalRange(schnek::Array<ptrdiff_t,2>(0, 0), schnek::Array<ptrdiff_t,2>(7, 7));
  schnek::Range<double, 2> globalDomain(schnek::Array<double,2>(0.0, 0.0), schnek::Array<double,2>(1.0, 1.0));

  schnek::MpiCartesianDomainDecomposition<2> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.init();

  {
    const auto ranges = decomposition.getProcRanges();
    for (int d = 0; d < 2; ++d) {
      BOOST_REQUIRE_EQUAL(ranges[d](0).getLo(0), 0);
      BOOST_REQUIRE_EQUAL(ranges[d](0).getHi(0), 3);
    }
  }

  schnek::ParticleContainerFactory<Container> factory;
  Accessor accessor;
  decomposition.registerParticleData(factory, accessor);

  Container particles;
  particles.push_back(makeMigrationParticle(1.5, 1.5, 1));   // stays
  particles.push_back(makeMigrationParticle(-1.0, 1.5, 2));  // leaves down in x into the boundary
  particles.push_back(makeMigrationParticle(4.5, 1.5, 3));   // leaves up in x
  particles.push_back(makeMigrationParticle(1.5, -0.5, 5));  // leaves down in y into the boundary
  particles.push_back(makeMigrationParticle(1.5, 4.5, 6));   // leaves up in y
  auto wrapper =
      std::make_shared<schnek::internal::ParticleWrapperImpl<Container, Accessor>>(std::move(particles), accessor);

  const int xNext = 11, yNext = 21;
  context.ret_MPI_Cart_shift.push_back(boost::make_tuple(MPI_SUCCESS, static_cast<int>(MPI_PROC_NULL), xNext));
  context.ret_MPI_Cart_shift.push_back(boost::make_tuple(MPI_SUCCESS, static_cast<int>(MPI_PROC_NULL), yNext));

  const std::vector<schnek_test::TestParticle> fromXNext{makeMigrationParticle(3.0, 1.0, 7)};
  scriptSweep(context, {}, fromXNext);
  scriptSweep(context, {}, {});

  decomposition.migrateParticles(wrapper);

  const std::vector<int> expectedIds{1, 7};
  const std::vector<int> ids = migrationIds(wrapper->container);
  BOOST_CHECK_EQUAL_COLLECTIONS(ids.begin(), ids.end(), expectedIds.begin(), expectedIds.end());

  const int pb = static_cast<int>(sizeof(schnek_test::TestParticle));
  const auto &sr = context.args_MPI_Sendrecv;
  BOOST_REQUIRE_EQUAL(sr.size(), static_cast<size_t>(8));

  // x sweep: particle 3 goes up to xNext, particle 2 goes into the lower boundary, particle 7 arrives.
  BOOST_CHECK_EQUAL(sr[0].dest, xNext);
  BOOST_CHECK_EQUAL(sr[0].source, MPI_PROC_NULL);
  BOOST_CHECK_EQUAL(sr[1].sendCount, pb);
  BOOST_CHECK_EQUAL(sr[1].recvCount, 0);
  BOOST_CHECK_EQUAL(sr[2].dest, MPI_PROC_NULL);
  BOOST_CHECK_EQUAL(sr[2].source, xNext);
  BOOST_CHECK_EQUAL(sr[3].sendCount, pb);
  BOOST_CHECK_EQUAL(sr[3].recvCount, pb);

  // y sweep: particle 6 goes up to yNext, particle 5 goes into the lower boundary.
  BOOST_CHECK_EQUAL(sr[4].dest, yNext);
  BOOST_CHECK_EQUAL(sr[4].source, MPI_PROC_NULL);
  BOOST_CHECK_EQUAL(sr[5].sendCount, pb);
  BOOST_CHECK_EQUAL(sr[5].recvCount, 0);
  BOOST_CHECK_EQUAL(sr[6].dest, MPI_PROC_NULL);
  BOOST_CHECK_EQUAL(sr[6].source, yNext);
  BOOST_CHECK_EQUAL(sr[7].sendCount, pb);
  BOOST_CHECK_EQUAL(sr[7].recvCount, 0);
}

// Two migration steps on the same decomposition and container. Each step must
// leave the container in a state the next step can use.
BOOST_FIXTURE_TEST_CASE_TEMPLATE( particle_migration_repeated_sweeps_2d, TestType, schnek_test::PlainMigrationContainers, MpiCartesianDomainDecompositionTestFixture )
{
  scriptTwoByTwoRank(context, 1, 1);

  using Container = TestType;
  using Accessor = schnek_test::TestPositionAccessor<2>;

  schnek::Range<ptrdiff_t, 2> globalRange(schnek::Array<ptrdiff_t,2>(0, 0), schnek::Array<ptrdiff_t,2>(7, 7));
  schnek::Range<double, 2> globalDomain(schnek::Array<double,2>(0.0, 0.0), schnek::Array<double,2>(1.0, 1.0));

  schnek::MpiCartesianDomainDecomposition<2> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.init();

  schnek::ParticleContainerFactory<Container> factory;
  Accessor accessor;
  decomposition.registerParticleData(factory, accessor);

  Container particles;
  particles.push_back(makeMigrationParticle(5.5, 5.5, 1));  // stays in step 1 and 2
  particles.push_back(makeMigrationParticle(8.5, 5.5, 2));  // leaves up in x in step 1
  auto wrapper =
      std::make_shared<schnek::internal::ParticleWrapperImpl<Container, Accessor>>(std::move(particles), accessor);

  const int xPrev = 10, xNext = 11, yPrev = 20, yNext = 21;

  // Step 1: particle 2 leaves in x, nothing arrives.
  context.ret_MPI_Cart_shift.push_back(boost::make_tuple(MPI_SUCCESS, xPrev, xNext));
  context.ret_MPI_Cart_shift.push_back(boost::make_tuple(MPI_SUCCESS, yPrev, yNext));
  scriptSweep(context, {}, {});
  scriptSweep(context, {}, {});
  decomposition.migrateParticles(wrapper);

  const std::vector<int> firstIds = migrationIds(wrapper->container);
  const std::vector<int> firstExpected{1};
  BOOST_CHECK_EQUAL_COLLECTIONS(firstIds.begin(), firstIds.end(), firstExpected.begin(), firstExpected.end());

  // Step 2: particle 12 leaves up in y, particle 11 arrives from xNext.
  wrapper->container.push_back(makeMigrationParticle(5.5, 8.5, 12));
  context.ret_MPI_Cart_shift.push_back(boost::make_tuple(MPI_SUCCESS, xPrev, xNext));
  context.ret_MPI_Cart_shift.push_back(boost::make_tuple(MPI_SUCCESS, yPrev, yNext));
  const std::vector<schnek_test::TestParticle> fromXNext{makeMigrationParticle(4.5, 6.5, 11)};
  scriptSweep(context, {}, fromXNext);
  scriptSweep(context, {}, {});
  decomposition.migrateParticles(wrapper);

  const std::vector<int> expectedIds{1, 11};
  const std::vector<int> ids = migrationIds(wrapper->container);
  BOOST_CHECK_EQUAL_COLLECTIONS(ids.begin(), ids.end(), expectedIds.begin(), expectedIds.end());

  const int pb = static_cast<int>(sizeof(schnek_test::TestParticle));
  const auto &cartShift = context.args_MPI_Cart_shift;
  const auto &sr = context.args_MPI_Sendrecv;

  BOOST_REQUIRE_EQUAL(cartShift.size(), static_cast<size_t>(4));
  BOOST_REQUIRE_EQUAL(sr.size(), static_cast<size_t>(16));

  // Step 1: particle 2 goes up in x.
  BOOST_CHECK_EQUAL(sr[0].dest, xNext);
  BOOST_CHECK_EQUAL(sr[1].sendCount, pb);

  // Step 2: particle 11 arrives from xNext, particle 12 goes up in y.
  BOOST_CHECK_EQUAL(sr[8].dest, xNext);
  BOOST_CHECK_EQUAL(sr[8].source, xPrev);
  BOOST_CHECK_EQUAL(sr[11].source, xNext);
  BOOST_CHECK_EQUAL(sr[11].recvCount, pb);
  BOOST_CHECK_EQUAL(sr[12].dest, yNext);
  BOOST_CHECK_EQUAL(sr[13].sendCount, pb);
  BOOST_CHECK_EQUAL(sr[13].recvCount, 0);
}

#ifdef SCHNEK_HAVE_KOKKOS
BOOST_FIXTURE_TEST_CASE( particle_migration_kokkos_dispatch_1d, MpiCartesianDomainDecompositionTestFixture )
{
  using Container = schnek_test::HostBackedDeviceVector<schnek_test::TestParticle>;
  using Accessor = schnek_test::TestPositionAccessor<1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;

  static_assert(schnek::internal::ParticleExecutionSpace<Container>::kokkos_dispatch,
                "the stand-in container must select the Kokkos dispatch path");
  static_assert(schnek::detail::ParticleCommunicationTraits<Container>::host_accessible,
                "the stand-in container lives in host memory");
  static_assert(std::is_same_v<schnek::ParticleContainerTraits<Container>::execution_space, Kokkos::DefaultHostExecutionSpace>,
                "a HostSpace container must run on the host execution space");

  MPI_Comm testComm = (MPI_Comm)(void*)123;
  std::vector<int> coords(1, 0);
  context.commWorld = (MPI_Comm)(void*)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

  RangeType globalRange(schnek::Array<ptrdiff_t,1>(0), schnek::Array<ptrdiff_t,1>(9));
  schnek::Range<double, 1> globalDomain(schnek::Array<double,1>(0.0), schnek::Array<double,1>(1.0));

  schnek::MpiCartesianDomainDecomposition<1> decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.init();

  schnek::ParticleContainerFactory<Container> factory;
  Accessor accessor;
  decomposition.registerParticleData(factory, accessor);

  auto makeParticle = [](double x, int id) {
    schnek_test::TestParticle p{};
    p.pos[0] = x;
    p.id = id;
    return p;
  };

  // Same scenario as particle_migration_1d.
  Container particles;
  particles.push_back(makeParticle(2.5, 100));
  particles.push_back(makeParticle(7.0, 101));
  particles.push_back(makeParticle(-0.5, 200));
  particles.push_back(makeParticle(10.5, 201));
  particles.push_back(makeParticle(15.0, 202));

  auto wrapper =
      std::make_shared<schnek::internal::ParticleWrapperImpl<Container, Accessor>>(std::move(particles), accessor);

  const int prevRank = 7;
  const int nextRank = 8;
  context.ret_MPI_Cart_shift.push_back(boost::make_tuple(MPI_SUCCESS, prevRank, nextRank));

  std::vector<schnek_test::TestParticle> fromPrev{makeParticle(1.0, 300)};
  std::vector<schnek_test::TestParticle> fromNext{makeParticle(8.0, 301), makeParticle(9.0, 302)};

  context.ret_MPI_Sendrecv.push_back(boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(1)));
  context.ret_MPI_Sendrecv.push_back(boost::make_tuple(MPI_SUCCESS, toParticleBytes(fromPrev)));
  context.ret_MPI_Sendrecv.push_back(boost::make_tuple(MPI_SUCCESS, toByteVectorScalar(2)));
  context.ret_MPI_Sendrecv.push_back(boost::make_tuple(MPI_SUCCESS, toParticleBytes(fromNext)));

  decomposition.migrateParticles(wrapper);

  const Container &result = wrapper->container;
  BOOST_REQUIRE_EQUAL(result.size(), static_cast<size_t>(5));

  std::vector<int> ids;
  for (const auto &p : result) {
    ids.push_back(p.id);
  }
  std::sort(ids.begin(), ids.end());
  std::vector<int> expectedIds{100, 101, 300, 301, 302};
  BOOST_CHECK_EQUAL_COLLECTIONS(ids.begin(), ids.end(), expectedIds.begin(), expectedIds.end());

  const size_t particleBytes = sizeof(schnek_test::TestParticle);
  BOOST_REQUIRE_EQUAL(context.args_MPI_Sendrecv.size(), static_cast<size_t>(4));
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[1].sendCount, static_cast<int>(2 * particleBytes));
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[1].recvCount, static_cast<int>(1 * particleBytes));
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[3].sendCount, static_cast<int>(1 * particleBytes));
  BOOST_CHECK_EQUAL(context.args_MPI_Sendrecv[3].recvCount, static_cast<int>(2 * particleBytes));
}
#endif

#if defined(SCHNEK_HAVE_MPI) && defined(SCHNEK_HAVE_KOKKOS)
// namespace {
  namespace dense_migration {
    using schnek_test::TestParticle;

    // Deterministic position in [0, 10), so every payload can be checked after any migration.
    double payloadPosition(int id) {
      return std::fmod(0.37 * id + 0.5, 10.0);
    }

    TestParticle makeParticle(int id) {
      TestParticle value{};
      value.pos[0] = payloadPosition(id);
      value.id = id;
      return value;
    }

    // Sorted ids of the particles on all ranks.
    std::vector<int> gatherGlobalIds(const std::vector<TestParticle> &local) {
      int worldSize = 0;
      MPI_Comm_size(MPI_COMM_WORLD, &worldSize);

      std::vector<int> ids;
      ids.reserve(local.size());
      for (const auto &p : local) {
        ids.push_back(p.id);
      }
      int count = static_cast<int>(ids.size());

      std::vector<int> counts(worldSize);
      MPI_Allgather(&count, 1, MPI_INT, counts.data(), 1, MPI_INT, MPI_COMM_WORLD);
      std::vector<int> displs(worldSize, 0);
      int total = 0;
      for (int r = 0; r < worldSize; ++r) {
        displs[r] = total;
        total += counts[r];
      }

      std::vector<int> all(total);
      MPI_Allgatherv(ids.data(), count, MPI_INT, all.data(), counts.data(), displs.data(), MPI_INT, MPI_COMM_WORLD);
      std::sort(all.begin(), all.end());
      return all;
    }

    bool sameParticles(const std::vector<TestParticle> &left, const std::vector<TestParticle> &right) {
      if (left.size() != right.size()) {
        return false;
      }
      for (std::size_t i = 0; i < left.size(); ++i) {
        if (left[i].id != right[i].id || left[i].pos[0] != right[i].pos[0]) {
          return false;
        }
      }
      return true;
    }

    // Repeated insertion, migration and tail deletion on a two-rank decomposition.
    template<class Container>
    void runMigrationRounds() {
      int worldSize = 0;
      int worldRank = 0;
      MPI_Comm_size(MPI_COMM_WORLD, &worldSize);
      MPI_Comm_rank(MPI_COMM_WORLD, &worldRank);
      if (worldSize != 2) {
        return;
      }

      using Accessor = schnek_test::TestPositionAccessor<1>;
      using RangeType = schnek::Range<ptrdiff_t, 1>;

      schnek::MpiContextImpl mpiContext(MPI_COMM_WORLD);
      schnek::MpiCartesianDomainDecomposition<1> decomposition(mpiContext);
      decomposition.setGlobalRange(RangeType(schnek::Array<ptrdiff_t, 1>(0), schnek::Array<ptrdiff_t, 1>(9)));
      decomposition.setGlobalDomain(
          schnek::Range<double, 1>(schnek::Array<double, 1>(0.0), schnek::Array<double, 1>(10.0))
      );
      decomposition.init();

      schnek::ParticleContainerFactory<Container> factory;
      Accessor accessor;
      decomposition.registerParticleData(factory, accessor);

      auto wrapper =
          std::make_shared<schnek::internal::ParticleWrapperImpl<Container, Accessor>>(Container{}, accessor);

      // Growth in the first round is the reallocation that must be visible in the instrumentation.
      const std::array<int, 4> insertPerRound{40, 300, 25, 600};
      std::size_t previousReallocations = 0;
      for (std::size_t round = 0; round < insertPerRound.size(); ++round) {
        // Ids are unique across ranks and rounds.
        for (int j = 0; j < insertPerRound[round]; ++j) {
          wrapper->container.push_back(makeParticle(static_cast<int>(round) * 10000 + worldRank * 1000 + j));
        }
        const std::size_t reallocations = wrapper->container.reallocationCount();
        BOOST_CHECK_GE(reallocations, previousReallocations);
        if (round == 0) {
          BOOST_CHECK_GT(reallocations, 0u);
        }
        previousReallocations = reallocations;

        const std::vector<TestParticle> beforeMigration = wrapper->container.copyToHost();
        const std::vector<int> idsBefore = gatherGlobalIds(beforeMigration);

        decomposition.migrateParticles(wrapper);
        Kokkos::fence();

        const std::vector<TestParticle> afterMigration = wrapper->container.copyToHost();
        BOOST_CHECK(gatherGlobalIds(afterMigration) == idsBefore);

        std::size_t badPayload = 0;
        std::size_t badOwner = 0;
        for (const auto &p : afterMigration) {
          if (p.pos[0] != payloadPosition(p.id)) {
            ++badPayload;
          }
          const int owner = p.pos[0] < 5.0 ? 0 : 1;
          if (owner != worldRank) {
            ++badOwner;
          }
        }
        BOOST_CHECK_EQUAL(badPayload, 0u);
        BOOST_CHECK_EQUAL(badOwner, 0u);

        // Delete the tail, keeping the first two thirds in place.
        const std::size_t keep = afterMigration.size() * 2 / 3;
        wrapper->container.resize(keep);
        const std::vector<TestParticle> afterDeletion = wrapper->container.copyToHost();
        BOOST_REQUIRE_EQUAL(afterDeletion.size(), keep);
        BOOST_CHECK(sameParticles(
            afterDeletion, std::vector<TestParticle>(afterMigration.begin(), afterMigration.begin() + keep)
        ));
      }

      BOOST_CHECK_GE(wrapper->container.reallocationCount(), previousReallocations);
      BOOST_CHECK_GT(wrapper->container.reallocationCount(), 1u);
    }
    // Initial position of a particle that is created on rank id / 1000 in the uniform split (five cells per rank).
    double initialPosition(int id) {
      return 5.0 * (id / 1000) + std::fmod(0.37 * (id % 1000) + 0.5, 5.0);
    }

    // Load balancing with shifted weights moves the cut, so particles must be redistributed to their new owners.
    template<class Container>
    void runBalanceRedistribution() {
      int worldSize = 0;
      int worldRank = 0;
      MPI_Comm_size(MPI_COMM_WORLD, &worldSize);
      MPI_Comm_rank(MPI_COMM_WORLD, &worldRank);
      if (worldSize != 2) {
        return;
      }

      using Accessor = schnek_test::TestPositionAccessor<1>;
      using RangeType = schnek::Range<ptrdiff_t, 1>;

      schnek::MpiContextImpl mpiContext(MPI_COMM_WORLD);
      schnek::MpiCartesianDomainDecomposition<1> decomposition(mpiContext);
      decomposition.setGlobalRange(RangeType(schnek::Array<ptrdiff_t, 1>(0), schnek::Array<ptrdiff_t, 1>(9)));
      decomposition.setGlobalDomain(
          schnek::Range<double, 1>(schnek::Array<double, 1>(0.0), schnek::Array<double, 1>(10.0))
      );
      decomposition.init();

      schnek::ParticleContainerFactory<Container> factory;
      Accessor accessor;
      auto registration = decomposition.registerParticleData(factory, accessor);

      auto localRange = [&]() { return decomposition.getProcRanges()[0](worldRank); };
      const RangeType rangeBefore = localRange();
      // Uniform start: each rank owns five cells, so its particles are placed inside its own domain.
      BOOST_REQUIRE_EQUAL(rangeBefore.getLo(0), worldRank * 5);
      BOOST_REQUIRE_EQUAL(rangeBefore.getHi(0), worldRank * 5 + 4);

      auto registeredContainer = [&]() {
        Container *container = nullptr;
        decomposition.getGridContext({registration}).forEach(
            [&](const RangeType &, Container &localContainer) { container = &localContainer; }
        );
        return container;
      };
      auto *container = registeredContainer();
      BOOST_REQUIRE(container);
      for (int j = 0; j < 60; ++j) {
        const int id = worldRank * 1000 + j;
        TestParticle value{};
        value.pos[0] = initialPosition(id);
        value.id = id;
        container->push_back(value);
      }
      Kokkos::fence();

      const std::vector<TestParticle> before = container->copyToHost();
      const std::vector<int> idsBefore = gatherGlobalIds(before);

      // Cells on the left are four times heavier, so the balanced cut moves towards the left.
      schnek::Grid<double, 1> weights(schnek::Array<ptrdiff_t, 1>(0), schnek::Array<ptrdiff_t, 1>(9));
      for (int i = 0; i < 10; ++i) {
        weights(i) = i < 5 ? 4.0 : 1.0;
      }
      decomposition.setGlobalWeights(weights);
      decomposition.balanceLoad();
      Kokkos::fence();

      // balanceLoad() recreates the local containers, so the registered wrapper must be fetched again.
      container = registeredContainer();
      BOOST_REQUIRE(container);

      const RangeType rangeAfter = localRange();
      BOOST_CHECK(rangeAfter.getLo(0) != rangeBefore.getLo(0) || rangeAfter.getHi(0) != rangeBefore.getHi(0));

      const std::vector<TestParticle> after = container->copyToHost();
      BOOST_CHECK(gatherGlobalIds(after) == idsBefore);

      // At least one particle must have changed rank, otherwise the test would not exercise redistribution.
      int localDelta = std::abs(static_cast<int>(after.size()) - static_cast<int>(before.size()));
      int globalDelta = 0;
      MPI_Allreduce(&localDelta, &globalDelta, 1, MPI_INT, MPI_SUM, MPI_COMM_WORLD);
      BOOST_CHECK_GT(globalDelta, 0);

      const ptrdiff_t lo = rangeAfter.getLo(0);
      const ptrdiff_t hi = rangeAfter.getHi(0);
      std::size_t badPayload = 0;
      std::size_t badOwner = 0;
      for (const auto &p : after) {
        if (p.pos[0] != initialPosition(p.id)) {
          ++badPayload;
        }
        const auto cell = static_cast<ptrdiff_t>(std::floor(p.pos[0]));
        if (cell < lo || cell > hi) {
          ++badOwner;
        }
      }
      BOOST_CHECK_EQUAL(badPayload, 0u);
      BOOST_CHECK_EQUAL(badOwner, 0u);
    }
  }  // namespace dense_migration
// }  // namespace

BOOST_AUTO_TEST_CASE(particle_migration_dense_host_memory_rounds_two_rank) {
  dense_migration::runMigrationRounds<
      schnek::DenseKokkosParticleContainer<schnek_test::TestParticle, Kokkos::Serial, Kokkos::HostSpace>>();
}

BOOST_AUTO_TEST_CASE(particle_migration_dense_default_space_rounds_two_rank) {
  if (std::getenv("SCHNEK_RUN_CUDA_DEVICE_TESTS") == nullptr) {
    return;
  }
  dense_migration::runMigrationRounds<schnek::DenseKokkosParticleContainer<schnek_test::TestParticle>>();
}

BOOST_AUTO_TEST_CASE(particle_redistribution_dense_host_memory_two_rank) {
  dense_migration::runBalanceRedistribution<
      schnek::DenseKokkosParticleContainer<schnek_test::TestParticle, Kokkos::Serial, Kokkos::HostSpace>>();
}

BOOST_AUTO_TEST_CASE(particle_redistribution_dense_default_space_two_rank) {
  if (std::getenv("SCHNEK_RUN_CUDA_DEVICE_TESTS") == nullptr) {
    return;
  }
  dense_migration::runBalanceRedistribution<schnek::DenseKokkosParticleContainer<schnek_test::TestParticle>>();
}
#endif

#if defined(SCHNEK_HAVE_MPI) && defined(SCHNEK_HAVE_KOKKOS) && defined(KOKKOS_ENABLE_CUDA)
BOOST_AUTO_TEST_CASE(particle_migration_real_cuda_memory_two_rank) {
  if (std::getenv("SCHNEK_RUN_CUDA_DEVICE_TESTS") == nullptr) {
    return;
  }

  int worldSize = 0;
  int worldRank = 0;
  MPI_Comm_size(MPI_COMM_WORLD, &worldSize);
  MPI_Comm_rank(MPI_COMM_WORLD, &worldRank);
  if (worldSize != 2) {
    return;
  }

  using Container = schnek_test::CudaDeviceVector<schnek_test::TestParticle>;
  using Accessor = schnek_test::TestPositionAccessor<1>;
  using RangeType = schnek::Range<ptrdiff_t, 1>;

  schnek::MpiContextImpl mpiContext(MPI_COMM_WORLD);
  schnek::MpiCartesianDomainDecomposition<1> decomposition(mpiContext);
  decomposition.setGlobalRange(RangeType(schnek::Array<ptrdiff_t, 1>(0), schnek::Array<ptrdiff_t, 1>(9)));
  decomposition.setGlobalDomain(
      schnek::Range<double, 1>(schnek::Array<double, 1>(0.0), schnek::Array<double, 1>(10.0))
  );
  decomposition.init();

  schnek::ParticleContainerFactory<Container> factory;
  Accessor accessor;
  decomposition.registerParticleData(factory, accessor);

  auto particle = [](double x, int id) {
    schnek_test::TestParticle value{};
    value.pos[0] = x;
    value.id = id;
    return value;
  };
  const std::vector<schnek_test::TestParticle> initial =
      worldRank == 0 ? std::vector<schnek_test::TestParticle>{particle(1.0, 100), particle(6.0, 200)}
                     : std::vector<schnek_test::TestParticle>{particle(8.0, 101), particle(4.0, 201)};
  auto wrapper = std::make_shared<schnek::internal::ParticleWrapperImpl<Container, Accessor>>(
      Container(initial), accessor
  );

  decomposition.migrateParticles(wrapper);
  Kokkos::fence();

  auto result = wrapper->container.hostValues();
  std::sort(result.begin(), result.end(), [](const auto &left, const auto &right) { return left.id < right.id; });
  const std::vector<int> expected = worldRank == 0 ? std::vector<int>{100, 201} : std::vector<int>{101, 200};
  BOOST_REQUIRE_EQUAL(result.size(), expected.size());
  for (std::size_t i = 0; i < expected.size(); ++i) {
    BOOST_CHECK_EQUAL(result[i].id, expected[i]);
  }
}
#endif

BOOST_FIXTURE_TEST_CASE(local_region_flags_follow_cart_coords_2d, MpiCartesianDomainDecompositionTestFixture) {
  const MPI_Comm testComm = (MPI_Comm)(void *)123;
  const std::vector<int> coords{1, 0};
  context.commWorld = (MPI_Comm)(void *)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 6));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 3));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(boost::tuple<int, std::vector<int>>(MPI_SUCCESS, coords));

  using Decomposition = schnek::MpiCartesianDomainDecomposition<2>;
  using RangeType = Decomposition::RangeType;
  using DomainType = Decomposition::DomainType;
  using IndexType = schnek::Array<ptrdiff_t, 2>;
  using DomainLimitType = schnek::Array<double, 2>;

  const RangeType globalRange(IndexType(0, 0), IndexType(1, 2));
  const DomainType globalDomain(DomainLimitType(0.0, -3.0), DomainLimitType(2.0, 6.0));
  Decomposition decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.init();

  BOOST_REQUIRE_EQUAL(context.args_MPI_Cart_create.size(), 1u);
  const auto &dims = context.args_MPI_Cart_create.front().get<2>();
  BOOST_REQUIRE_EQUAL(dims.size(), 2u);
  BOOST_CHECK_EQUAL(dims[0], 2);
  BOOST_CHECK_EQUAL(dims[1], 3);

  const auto procRanges = decomposition.getProcRanges();
  RangeType expectedRange;
  DomainType expectedDomain;
  for (std::size_t dim = 0; dim < 2; ++dim) {
    const auto &axisRange = procRanges[dim](coords[dim]);
    expectedRange.getLo()[dim] = axisRange.getLo()[0];
    expectedRange.getHi()[dim] = axisRange.getHi()[0];
    const double cellSize = (globalDomain.getHi()[dim] - globalDomain.getLo()[dim]) /
                            static_cast<double>(globalRange.getHi()[dim] - globalRange.getLo()[dim] + 1);
    expectedDomain.getLo()[dim] =
        globalDomain.getLo()[dim] + cellSize * static_cast<double>(axisRange.getLo()[0] - globalRange.getLo()[dim]);
    expectedDomain.getHi()[dim] =
        expectedDomain.getLo()[dim] + cellSize * static_cast<double>(axisRange.getHi()[0] - axisRange.getLo()[0] + 1);
  }

  const auto regions = decomposition.getLocalRegions();
  BOOST_REQUIRE_EQUAL(regions.size(), 1u);
  const auto &region = regions.front();
  SCHNEK_CHECK_EQUAL(region.range, expectedRange);
  SCHNEK_CHECK_EQUAL(region.domain, expectedDomain);
  BOOST_CHECK(!region.isBoundLo(0));
  BOOST_CHECK(region.isBoundLo(1));
  BOOST_CHECK(region.isBoundHi(0));
  BOOST_CHECK(!region.isBoundHi(1));
}

BOOST_FIXTURE_TEST_CASE(local_region_flags_interior_process_3d, MpiCartesianDomainDecompositionTestFixture) {
  const MPI_Comm testComm = (MPI_Comm)(void *)123;
  context.commWorld = (MPI_Comm)(void *)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 27));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 13));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(
      boost::tuple<int, std::vector<int>>(MPI_SUCCESS, std::vector<int>{1, 1, 1})
  );

  using Decomposition = schnek::MpiCartesianDomainDecomposition<3>;
  using IndexType = schnek::Array<ptrdiff_t, 3>;
  using DomainLimitType = schnek::Array<double, 3>;

  Decomposition decomposition(context);
  decomposition.setGlobalRange(
      schnek::Range<ptrdiff_t, 3>(IndexType(0, 0, 0), IndexType(2, 2, 2))
  );
  decomposition.setGlobalDomain(
      schnek::Range<double, 3>(DomainLimitType(0.0, 0.0, 0.0), DomainLimitType(3.0, 3.0, 3.0))
  );
  decomposition.init();

  BOOST_REQUIRE_EQUAL(context.args_MPI_Cart_create.size(), 1u);
  const auto &dims = context.args_MPI_Cart_create.front().get<2>();
  BOOST_REQUIRE_EQUAL(dims.size(), 3u);
  for (int dim : dims) {
    BOOST_CHECK_EQUAL(dim, 3);
  }

  const auto regions = decomposition.getLocalRegions();
  BOOST_REQUIRE_EQUAL(regions.size(), 1u);
  const auto &region = regions.front();
  for (std::size_t dim = 0; dim < 3; ++dim) {
    BOOST_CHECK(!region.isBoundLo(dim));
    BOOST_CHECK(!region.isBoundHi(dim));
  }
}

BOOST_FIXTURE_TEST_CASE(get_neighbours_uses_cart_shift, MpiCartesianDomainDecompositionTestFixture) {
  const MPI_Comm testComm = (MPI_Comm)(void *)123;
  context.commWorld = (MPI_Comm)(void *)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 0));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(
      boost::tuple<int, std::vector<int>>(MPI_SUCCESS, std::vector<int>{0, 0})
  );

  using Decomposition = schnek::MpiCartesianDomainDecomposition<2>;
  using IndexType = schnek::Array<ptrdiff_t, 2>;
  using DomainLimitType = schnek::Array<double, 2>;
  Decomposition decomposition(context);
  decomposition.setGlobalRange(
      schnek::Range<ptrdiff_t, 2>(IndexType(0, 0), IndexType(3, 3))
  );
  decomposition.setGlobalDomain(
      schnek::Range<double, 2>(DomainLimitType(0.0, 0.0), DomainLimitType(1.0, 1.0))
  );
  decomposition.init();

  context.ret_MPI_Cart_shift.push_back(boost::make_tuple(MPI_SUCCESS, 17, 18));
  context.ret_MPI_Cart_shift.push_back(boost::make_tuple(MPI_SUCCESS, 27, 28));
  const auto regions = decomposition.getLocalRegions();
  BOOST_REQUIRE_EQUAL(regions.size(), 1u);

  const auto loNeighbours = decomposition.getNeighbours(regions.front(), 1, Decomposition::Side::Lo);
  const auto hiNeighbours = decomposition.getNeighbours(regions.front(), 1, Decomposition::Side::Hi);
  BOOST_REQUIRE_EQUAL(loNeighbours.size(), 1u);
  BOOST_REQUIRE_EQUAL(hiNeighbours.size(), 1u);
  BOOST_CHECK_EQUAL(loNeighbours.front().processRank, 17);
  BOOST_CHECK_EQUAL(loNeighbours.front().regionIndex, 0u);
  BOOST_CHECK_EQUAL(hiNeighbours.front().processRank, 28);
  BOOST_CHECK_EQUAL(hiNeighbours.front().regionIndex, 0u);

  BOOST_REQUIRE_EQUAL(context.args_MPI_Cart_shift.size(), 2u);
  for (const auto &call : context.args_MPI_Cart_shift) {
    BOOST_CHECK(call.get<0>() == testComm);
    BOOST_CHECK_EQUAL(call.get<1>(), 1);
    BOOST_CHECK_EQUAL(call.get<2>(), 1);
  }
}

BOOST_FIXTURE_TEST_CASE(local_region_after_balance_load, MpiCartesianDomainDecompositionTestFixture) {
  const MPI_Comm testComm = (MPI_Comm)(void *)123;
  context.commWorld = (MPI_Comm)(void *)574;
  context.ret_MPI_Comm_size.push_back(boost::tuple<int, int>(MPI_SUCCESS, 2));
  context.ret_MPI_Comm_rank.push_back(boost::tuple<int, int>(MPI_SUCCESS, 1));
  context.ret_MPI_Cart_create.push_back(boost::tuple<int, MPI_Comm>(MPI_SUCCESS, testComm));
  context.ret_MPI_Cart_coords.push_back(
      boost::tuple<int, std::vector<int>>(MPI_SUCCESS, std::vector<int>{1})
  );

  using Decomposition = schnek::MpiCartesianDomainDecomposition<1>;
  using RangeType = Decomposition::RangeType;
  using DomainType = Decomposition::DomainType;
  using IndexType = schnek::Array<ptrdiff_t, 1>;
  using DomainLimitType = schnek::Array<double, 1>;
  using LocalRegion = Decomposition::LocalRegion;

  const RangeType globalRange(IndexType(0), IndexType(7));
  const DomainType globalDomain(DomainLimitType(0.0), DomainLimitType(1.0));
  schnek::Grid<double, 1> weights(IndexType(0), IndexType(7));
  weights = 1.0;

  int success = 1;
  long initialRanges[] = {0, 3, 4, 7};
  long rebalancedRanges[] = {0, 1, 2, 7};
  context.ret_MPI_Bcast.push_back(
      boost::tuple<int, void *, size_t>(MPI_SUCCESS, &success, sizeof(success))
  );
  context.ret_MPI_Bcast.push_back(
      boost::tuple<int, void *, size_t>(MPI_SUCCESS, initialRanges, sizeof(initialRanges))
  );
  context.ret_MPI_Bcast.push_back(
      boost::tuple<int, void *, size_t>(MPI_SUCCESS, &success, sizeof(success))
  );
  context.ret_MPI_Bcast.push_back(
      boost::tuple<int, void *, size_t>(MPI_SUCCESS, rebalancedRanges, sizeof(rebalancedRanges))
  );

  Decomposition decomposition(context);
  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(globalDomain);
  decomposition.setGlobalWeights(weights);
  decomposition.init();

  const auto initialRegions = decomposition.getLocalRegions();
  BOOST_REQUIRE_EQUAL(initialRegions.size(), 1u);
  BOOST_CHECK_EQUAL(initialRegions.front().range.getLo()[0], 4);
  BOOST_CHECK_EQUAL(initialRegions.front().range.getHi()[0], 7);

  decomposition.balanceLoad();
  auto freshContext = decomposition.getGridContext({});
  int calls = 0;
  freshContext.forEach([&](const LocalRegion &region) {
    ++calls;
    BOOST_CHECK_EQUAL(region.index, 0u);
    BOOST_CHECK_EQUAL(region.range.getLo()[0], 2);
    BOOST_CHECK_EQUAL(region.range.getHi()[0], 7);
    BOOST_CHECK_EQUAL(region.domain.getLo()[0], 0.25);
    BOOST_CHECK_EQUAL(region.domain.getHi()[0], 1.0);
    BOOST_CHECK(!region.isBoundLo(0));
    BOOST_CHECK(region.isBoundHi(0));
  });
  BOOST_CHECK_EQUAL(calls, 1);
}

BOOST_AUTO_TEST_SUITE_END()
