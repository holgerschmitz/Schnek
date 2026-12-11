/*
 * fieldtools.t
 *
 * Created on: 31 Aug 2012
 * Author: Holger Schmitz
 * Email: holger@notjustphysics.com
 *
 * Copyright 2012 Holger Schmitz
 *
 * This file is part of Schnek.
 *
 * Schnek is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * Schnek is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with Schnek.  If not, see <http://www.gnu.org/licenses/>.
 *
 */

#include "../grid/range.hpp"

namespace schnek {

  namespace internal {
    template<typename HostView, typename IndexType, typename T, size_t... Dims>
    void assignFieldMirror(HostView &host, const IndexType &offset, const T &value, std::index_sequence<Dims...>) {
      host(offset[Dims]...) = value;
    }
  }  // namespace internal

  template<
      typename FieldType,
      size_t rank,
      template<size_t>
      class DecompositionCheckingPolicy,
      template<size_t>
      class ArrayCheckingPolicy>
  void fill_field(
      GridRegistration registration,
      DomainDecomposition<rank, DecompositionCheckingPolicy> &decomposition,
      Array<double, rank, ArrayCheckingPolicy> &coords,
      typename FieldType::value_type &value,
      DependencyUpdater &updater
  ) {
    static_assert(FieldType::Rank == rank, "Field and decomposition ranks must match");
    using Decomposition = DomainDecomposition<rank, DecompositionCheckingPolicy>;
    using IndexType = typename Decomposition::RangeType::LimitType;
    auto context = decomposition.getGridContext({registration});

    if constexpr (!FieldType::iteration_device_capture) {
      context.template forEachCell<FieldType>([&](const IndexType &pos, FieldType &field) {
        // forEachCell sweeps the local region, which may exceed a sub-range registration.
        const auto inner = field.getInnerRange();
        for (size_t d = 0; d < rank; ++d) {
          if (pos[d] < inner.getLo()[d] || pos[d] > inner.getHi()[d]) {
            return;
          }
        }
        for (size_t d = 0; d < rank; ++d) {
          coords[d] = field.indexToPosition(d, pos[d]);
        }
        updater.update();
        field[pos] = value;
      });
    } else {
#ifdef SCHNEK_HAVE_KOKKOS
      context.forEach([&](const typename Decomposition::RangeType &range, FieldType &field) {
        auto host = Kokkos::create_mirror(field.getKokkosView());
        // Preserve ghost cells, which are outside the context's inner range.
        Kokkos::deep_copy(host, field.getKokkosView());
        RangeCIterationPolicy<rank>::forEach(range, [&](const IndexType &pos) {
          for (size_t d = 0; d < rank; ++d) {
            coords[d] = field.indexToPosition(d, pos[d]);
          }
          updater.update();
          typename FieldType::IndexType offset(pos - field.getLo());
          internal::assignFieldMirror(host, offset, value, std::make_index_sequence<rank>{});
        });
        Kokkos::deep_copy(field.getKokkosView(), host);
      });
#else
      static_assert(!FieldType::iteration_device_capture, "Device field filling requires Kokkos");
#endif
    }
  }

  template<
      typename FieldType,
      size_t rank,
      template<size_t>
      class DecompositionCheckingPolicy,
      template<size_t>
      class ArrayCheckingPolicy>
  void fill_field(
      GridRegistration registration,
      DomainDecomposition<rank, DecompositionCheckingPolicy> &decomposition,
      Array<double, rank, ArrayCheckingPolicy> &coords,
      typename FieldType::value_type &value,
      DependencyUpdater &updater,
      pParameter dependent
  ) {
    updater.clearDependent();
    updater.addDependent(dependent);
    fill_field<FieldType>(registration, decomposition, coords, value, updater);
  }

  template<
      typename T,
      size_t rank,
      template<size_t>
      class ArrayCheckingPolicy,
      template<typename, size_t>
      class... GridPolicies>
  void fill_field(
      Field<T, rank, GridPolicies...> &field,
      Array<double, rank, ArrayCheckingPolicy> &coords,
      T &value,
      DependencyUpdater &updater
  ) {
    Range<ptrdiff_t, rank> domain(field.getLo(), field.getHi());

    typename Range<ptrdiff_t, rank>::iterator it = domain.begin();
    typename Range<ptrdiff_t, rank>::iterator end = domain.end();
    while (it != end) {
      const typename Range<ptrdiff_t, rank>::LimitType &pos = *it;
      //    std::cerr << " fill_field (";
      //    for (size_t i=0; i<rank; ++i)
      //      std::cerr << " " << pos[i];
      //    std::cerr << ") (";
      for (size_t i = 0; i < rank; ++i) {
        coords[i] = field.indexToPosition(i, pos[i]);
        //      std::cerr << " " << coords[i];
      }
      //    std::cerr << ")" << std::endl;
      updater.update();
      field.get(pos) = value;
      ++it;
    }
  }

  template<
      typename T,
      size_t rank,
      template<size_t>
      class ArrayCheckingPolicy,
      template<typename, size_t>
      class... GridPolicies>
  void fill_field(
      Field<T, rank, GridPolicies...> &field,
      Array<double, rank, ArrayCheckingPolicy> &coords,
      T &value,
      DependencyUpdater &updater,
      pParameter dependent
  ) {
    updater.clearDependent();
    updater.addDependent(dependent);
    fill_field(field, coords, value, updater);
  }

}  // namespace schnek
