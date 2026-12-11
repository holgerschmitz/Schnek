/*
 * fieldtools.hpp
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

#ifndef SCHNEK_FIELDTOOLS_HPP_
#define SCHNEK_FIELDTOOLS_HPP_

#include "../decomposition/domaindecomposition.hpp"
#include "../grid/field.hpp"
#include "../variables/dependencies.hpp"

namespace schnek {

  /**
   * Fill the inner cells of every local field in a registration.
   * FieldType must match the registered field type. Kokkos-backed fields are
   * filled serially on a host mirror so equation evaluation stays on the CPU.
   * Ghost cells are left unchanged.
   */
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
  );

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
  );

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
  );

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
  );

  class FieldFiller {
    private:
      class implBase {
        public:
          virtual void fill() = 0;
      };

      template<
          typename T,
          size_t rank,
          template<size_t>
          class ArrayCheckingPolicy,
          template<typename, size_t>
          class... GridPolicies>
      class impl : public implBase {
        private:
          Field<T, rank, GridPolicies...> &field;
          Array<double, rank, ArrayCheckingPolicy> &coords;
          T &value;
          DependencyUpdater &updater;

        public:
          impl(
              Field<T, rank, GridPolicies...> &field_,
              Array<double, rank, ArrayCheckingPolicy> &coords_,
              T &value_,
              DependencyUpdater &updater_
          )
              : field(field_), coords(coords_), value(value_), updater(updater_) {}

          void fill() { fill_field(field, coords, value, updater); }
      };

      typedef std::shared_ptr<implBase> pImplBase;
      std::list<pImplBase> implementations;

    public:
      template<size_t rank, template<size_t> class ArrayCheckingPolicy>
      class fieldAdder {
        private:
          friend class FieldFiller;
          Array<double, rank, ArrayCheckingPolicy> &coords;
          DependencyUpdater &updater;
          std::list<pImplBase> &implementations;

          fieldAdder(
              Array<double, rank, ArrayCheckingPolicy> &coords_,
              DependencyUpdater &updater_,
              std::list<pImplBase> &implementations_
          )
              : coords(coords_), updater(updater_), implementations(implementations_) {}

        public:
          template<typename T, template<typename, size_t> typename... Policies>
          fieldAdder &operator()(Field<T, rank, Policies...> &field, T &value) {
            pImplBase i(new impl<T, rank, ArrayCheckingPolicy, Policies...>(field, coords, value, updater));
            implementations.push_back(i);
            return *this;
          }
      };

      FieldFiller() {}

      template<size_t rank, template<size_t> class ArrayCheckingPolicy>
      fieldAdder<rank, ArrayCheckingPolicy> &set(
          Array<double, rank, ArrayCheckingPolicy> &coords, DependencyUpdater &updater
      ) {
        static fieldAdder<rank, ArrayCheckingPolicy> adder(coords, updater, implementations);
        return adder;
      }

      void clear() { implementations.clear(); }

      void fillFields() {
        for (pImplBase i : implementations) i->fill();
      }
  };

}  // namespace schnek

#include "fieldtools.t"

#endif  // FIELDFILLER_HPP_
