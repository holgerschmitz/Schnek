/*
 * mock_domain_decomposition.hpp
 *
 * Created on: 28 Jan 2026
 * Author: Holger Schmitz
 */

#ifndef SCHNEK_TESTSUITE_DECOMPOSITION_MOCK_DOMAIN_DECOMPOSITION_HPP_
#define SCHNEK_TESTSUITE_DECOMPOSITION_MOCK_DOMAIN_DECOMPOSITION_HPP_

#include <decomposition/domaindecomposition.hpp>

namespace schnek {
  namespace test {

    /**
     * @brief Mock implementation of DomainDecomposition for testing
     *
     * This mock exposes the protected addLocalRange method so that tests
     * can add local ranges and verify the grid registration and forEach functionality.
     */
    template<size_t rank, template<size_t> class CheckingPolicy = schnek::ArrayNoArgCheck>
    class MockDomainDecomposition : public schnek::DomainDecomposition<rank, CheckingPolicy> {
      public:
        using Base = schnek::DomainDecomposition<rank, CheckingPolicy>;
        using RangeType = typename Base::RangeType;
        using DomainType = typename Base::DomainType;
        using LocalRegion = typename Base::LocalRegion;
        using Neighbour = typename Base::Neighbour;
        using Side = typename Base::Side;
        using RegistrationVariant = typename Base::RegistrationVariant;

        MockDomainDecomposition() : Base() {}

        void init() override {
          if (this->localRangeCount() == 0) {
            this->addLocalRange(this->globalRange, this->globalDomain);
          }
        }
        void balanceLoad() override {}
        int getUniqueId() const override { return 0; }
        bool master() const override { return true; }
        int numProcs() const override { return 1; }

        std::vector<Neighbour> getNeighbours(const LocalRegion &region, std::size_t dim, Side side) const override {
          SCHNEK_ASSERT(dim < rank, "Dimension out of range");
          SCHNEK_ASSERT(region.index < this->localRangeCount(), "Invalid local region index");

          const ptrdiff_t shiftedCell =
              side == Side::Lo
                  ? (region.range.getLo()[dim] == this->globalRange.getLo()[dim]
                         ? this->globalRange.getHi()[dim]
                         : region.range.getLo()[dim] - 1)
                  : (region.range.getHi()[dim] == this->globalRange.getHi()[dim]
                         ? this->globalRange.getLo()[dim]
                         : region.range.getHi()[dim] + 1);

          std::vector<Neighbour> neighbours;
          for (const LocalRegion &candidate : this->getLocalRegions()) {
            bool intersectsFace = true;
            for (std::size_t d = 0; d < rank; ++d) {
              if (d == dim) {
                if (shiftedCell < candidate.range.getLo()[d] || shiftedCell > candidate.range.getHi()[d]) {
                  intersectsFace = false;
                  break;
                }
              } else if (candidate.range.getHi()[d] < region.range.getLo()[d] ||
                         candidate.range.getLo()[d] > region.range.getHi()[d]) {
                intersectsFace = false;
                break;
              }
            }
            if (intersectsFace) {
              neighbours.push_back({0, candidate.index});
            }
          }
          return neighbours;
        }

        void exchangeGrid(const schnek::internal::pGridWrapper &wrapper, bool useFieldInfo) override {
          (void)wrapper;
          (void)useFieldInfo;
        }

        void accumulate(const schnek::internal::pGridWrapper &wrapper, bool useFieldInfo) override {
          (void)wrapper;
          (void)useFieldInfo;
        }

        void migrateParticles(const schnek::internal::pParticleWrapper &wrapper) override { (void)wrapper; }

        double avgReduce(double value) const override { return value; }
        int avgReduce(int value) const override { return value; }
        long avgReduce(long value) const override { return value; }

        double sumReduce(double value) const override { return value; }
        int sumReduce(int value) const override { return value; }
        long sumReduce(long value) const override { return value; }

        double maxReduce(double value) const override { return value; }
        int maxReduce(int value) const override { return value; }
        long maxReduce(long value) const override { return value; }

        double minReduce(double value) const override { return value; }
        int minReduce(int value) const override { return value; }
        long minReduce(long value) const override { return value; }

        void testAddLocalRange(RangeType range, DomainType domain) {
          this->addLocalRange(range, domain);
        }

        void testClearLocalRanges() {
          this->clearLocalRanges();
        }

        template<class GridType>
        schnek::GridRegistration registerField(const schnek::GridFactory<GridType> &factory) {
          return this->registerFieldImpl(factory);
        }

        template<class GridType>
        schnek::GridRegistration registerField(const schnek::GridFactory<GridType> &factory, const RangeType &subRange) {
          return this->registerFieldImpl(factory, subRange);
        }

        template<class ContainerType, class PositionAccessor>
        schnek::ParticleRegistration registerParticleData(
            const schnek::ParticleContainerFactory<ContainerType> &factory, PositionAccessor accessor
        ) {
          return this->registerParticleDataImpl(factory, std::move(accessor));
        }

        template<class GridType>
        typename Base::template ProjectedRegistration<GridType::Rank> registerProjection(
            schnek::GridFactory<GridType> &factory,
            const std::array<size_t, GridType::Rank> &axes
        ) {
          return this->registerFieldProjectionImpl(factory, axes);
        }
    };

  }  // namespace test
}  // namespace schnek

#endif  // SCHNEK_TESTSUITE_DECOMPOSITION_MOCK_DOMAIN_DECOMPOSITION_HPP_
