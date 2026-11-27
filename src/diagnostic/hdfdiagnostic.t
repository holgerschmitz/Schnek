/*
 * hdfdiagnostic.t
 *
 * Created on: 23 Oct 2012
 * Author: hschmitz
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

#if defined(H5_HAVE_PARALLEL) && defined(SCHNEK_USE_HDF_PARALLEL)
#include <mpi.h>
#endif

#include <algorithm>

#include "../grid/field.hpp"
#include "../util/exceptions.hpp"
#include "../util/logger.hpp"

namespace schnek {

  template<typename T>
  void HdfAttributes::set(std::string name, const T *value, hsize_t dims) {
    pInfo info(new Info);
    info->type = H5DataType<T>::type;
    const char *bytes = reinterpret_cast<const char *>(value);
    info->buffer.assign(bytes, bytes + dims * sizeof(T));
    info->dims = dims;
    this->attributes[name] = info;
  }

  template<typename T>
  void HdfAttributes::set(std::string name, const T &value, hsize_t dims) {
    pInfo info(new Info);
    info->type = H5DataType<T>::type;
    const char *bytes = reinterpret_cast<const char *>(&value);
    info->buffer.assign(bytes, bytes + dims * sizeof(T));
    info->dims = dims;
    this->attributes[name] = info;
  }

  template<typename FieldType>
  void HdfIStream::readGrid(GridContainer<FieldType> &g) {
    std::string dset_name = getNextBlockName();

    typedef typename FieldType::IndexType IndexType;
    typedef typename FieldType::SizeType SizeType;
    typedef typename FieldType::value_type T;

    SizeType mdims = g.grid.getDims();
    IndexType mlo = g.grid.getLo();
    IndexType mhi = g.grid.getHi();

    IndexType llo = g.local_min;
    IndexType lhi = g.local_max;

    hsize_t dims[FieldType::Rank];

    hsize_t locdims[FieldType::Rank];
    hsize_t memdims[FieldType::Rank];
    hsize_t locstart[FieldType::Rank];
    hsize_t memstart[FieldType::Rank];

    for (size_t i = 0; i < FieldType::Rank; ++i) {
      // maybe use [FieldType::Rank-1-i] as index on the LHS
      ptrdiff_t gmin = g.global_min[i];
      dims[i] = 1 + g.global_max[i] - gmin;
      locdims[i] = lhi[i] - llo[i] + 1;
      locstart[i] = llo[i] - gmin;
      memdims[i] = mhi[i] - mlo[i] + 1;
      memstart[i] = llo[i] - mlo[i];

      SCHNEK_ASSERT(
          dims[i] >= (locstart[i] + locdims[i]),
          "HdfIStream::readGrid: local region exceeds global extent in dimension "
              << i << "\n  global size: " << dims[i] << "\n  global min: " << gmin << "\n  global max: "
              << g.global_max[i] << "\n  local start: " << locstart[i] << "\n  mlo: " << mlo[i] << "\n  mhi: " << mhi[i]
              << "\n  llo: " << llo[i] << "\n  lhi: " << lhi[i] << "\n  local size: " << locdims[i]
      );
    }

    T *data = g.grid.getRawData();
    /* open the dataset collectively */
    hid_t dataset = H5Dopen2(file_id, dset_name.c_str(), H5P_DEFAULT);
    SCHNEK_ASSERT(dataset >= 0, "HdfIStream::readGrid: could not open dataset " << dset_name);

#if defined(H5_HAVE_PARALLEL) && defined(SCHNEK_USE_HDF_PARALLEL)
    /* create a file dataspace independently */
    hid_t file_dataspace = H5Dget_space(dataset);
    SCHNEK_ASSERT(file_dataspace >= 0, "HdfIStream::readGrid: could not get file dataspace");
    SCHNEK_H5CHECK(H5Sselect_hyperslab(file_dataspace, H5S_SELECT_SET, locstart, NULL, locdims, NULL));

    /* create a memory dataspace independently */
    hid_t mem_dataspace = H5Screate_simple(FieldType::Rank, memdims, NULL);
    SCHNEK_ASSERT(mem_dataspace >= 0, "HdfIStream::readGrid: could not create memory dataspace");
    SCHNEK_H5CHECK(H5Sselect_hyperslab(mem_dataspace, H5S_SELECT_SET, memstart, NULL, locdims, NULL));

    /* read the data independently */
    SCHNEK_H5CHECK(H5Dread(dataset, H5DataType<T>::type, mem_dataspace, file_dataspace, H5P_DEFAULT, data));

    /* release all IDs created */
    H5Sclose(mem_dataspace);
    H5Sclose(file_dataspace);
#else
    /* read the data on single processor */
    SCHNEK_H5CHECK(H5Dread(dataset, H5DataType<T>::type, H5S_ALL, H5S_ALL, H5P_DEFAULT, data));
#endif

    /* close dataset collectively */
    SCHNEK_H5CHECK(H5Dclose(dataset));
  }

  template<typename T, size_t rank>
  void HdfOStream::writeDataset(const HdfDatasetLayout<rank> &layout, const std::vector<HdfPiece<T, rank> > &pieces) {
    if (!active) {
      return;
    }

    std::string dset_name = getNextBlockName();

    hsize_t dims[rank];
    for (size_t i = 0; i < rank; ++i) {
      dims[i] = 1 + layout.globalMax[i] - layout.globalMin[i];
    }

    for (const HdfPiece<T, rank> &piece : pieces) {
      for (size_t i = 0; i < rank; ++i) {
        SCHNEK_ASSERT(
            piece.localMin[i] >= layout.globalMin[i] && piece.localMax[i] <= layout.globalMax[i],
            "HdfOStream::writeDataset: piece exceeds global extent in dimension "
                << i << " (global " << layout.globalMin[i] << ".." << layout.globalMax[i] << ", local "
                << piece.localMin[i] << ".." << piece.localMax[i] << ")"
        );
        SCHNEK_ASSERT(
            piece.localMin[i] >= piece.memLo[i] && piece.localMax[i] <= piece.memHi[i],
            "HdfOStream::writeDataset: piece exceeds buffer extent in dimension " << i
        );
      }
    }

    hid_t sid = H5Screate_simple(rank, dims, NULL);
    SCHNEK_ASSERT(sid > -1, "HdfOStream::writeDataset: could not create dataspace");

    hid_t dataset =
        H5Dcreate2(file_id, dset_name.c_str(), H5DataType<T>::type, sid, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
    SCHNEK_ASSERT(dataset > -1, "HdfOStream::writeDataset: could not create dataset " << dset_name);

    size_t rounds = pieces.size();
#if defined(H5_HAVE_PARALLEL) && defined(SCHNEK_USE_HDF_PARALLEL)
    // all processes must make the same number of collective writes
    unsigned long localRounds = rounds;
    unsigned long maxRounds = 0;
    MPI_Allreduce(&localRounds, &maxRounds, 1, MPI_UNSIGNED_LONG, MPI_MAX, mpiComm);
    rounds = std::max<size_t>(maxRounds, 1);
#endif

    for (size_t round = 0; round < rounds; ++round) {
      hid_t file_dataspace = H5Dget_space(dataset);
      SCHNEK_ASSERT(file_dataspace > -1, "HdfOStream::writeDataset: could not get file dataspace");

      if (round < pieces.size()) {
        const HdfPiece<T, rank> &piece = pieces[round];

        hsize_t locdims[rank];
        hsize_t memdims[rank];
        hsize_t locstart[rank];
        hsize_t memstart[rank];
        bool empty = false;

        for (size_t i = 0; i < rank; ++i) {
          locdims[i] = piece.localMax[i] >= piece.localMin[i] ? 1 + piece.localMax[i] - piece.localMin[i] : 0;
          locstart[i] = piece.localMin[i] - layout.globalMin[i];
          memdims[i] = 1 + piece.memHi[i] - piece.memLo[i];
          memstart[i] = piece.localMin[i] - piece.memLo[i];
          if (locdims[i] == 0) empty = true;
        }

        hid_t mem_dataspace = H5Screate_simple(rank, memdims, NULL);
        SCHNEK_ASSERT(mem_dataspace > -1, "HdfOStream::writeDataset: could not create memory dataspace");

        if (empty) {
          H5Sselect_none(file_dataspace);
          H5Sselect_none(mem_dataspace);
        } else {
          SCHNEK_H5CHECK(H5Sselect_hyperslab(file_dataspace, H5S_SELECT_SET, locstart, NULL, locdims, NULL));
          SCHNEK_H5CHECK(H5Sselect_hyperslab(mem_dataspace, H5S_SELECT_SET, memstart, NULL, locdims, NULL));
        }

        SCHNEK_H5CHECK(H5Dwrite(dataset, H5DataType<T>::type, mem_dataspace, file_dataspace, dxpl_id, piece.data));
        H5Sclose(mem_dataspace);
      } else {
        // padding round: participate in the collective write without data
        hsize_t memdims[rank];
        for (size_t i = 0; i < rank; ++i) memdims[i] = 1;

        hid_t mem_dataspace = H5Screate_simple(rank, memdims, NULL);
        SCHNEK_ASSERT(mem_dataspace > -1, "HdfOStream::writeDataset: could not create memory dataspace");
        H5Sselect_none(file_dataspace);
        H5Sselect_none(mem_dataspace);

        const T dummy = T();
        SCHNEK_H5CHECK(H5Dwrite(dataset, H5DataType<T>::type, mem_dataspace, file_dataspace, dxpl_id, &dummy));
        H5Sclose(mem_dataspace);
      }
      H5Sclose(file_dataspace);
    }

    /* now write the attributes from the lowest active rank (rank 0 of the active communicator) */
    int mpi_rank = 0;
#if defined(H5_HAVE_PARALLEL) && defined(SCHNEK_USE_HDF_PARALLEL)
    MPI_Comm_rank(mpiComm, &mpi_rank);
#endif

    if (mpi_rank == 0) {
      typedef std::pair<std::string, HdfAttributes::pInfo> attPair;
      for (attPair p : attributes->attributes) {
        HdfAttributes::Info &info = *(p.second);

        const hid_t dataspace_id = H5Screate_simple(1, &info.dims, NULL);
        const hid_t attribute_id =
            H5Acreate2(dataset, p.first.c_str(), info.type, dataspace_id, H5P_DEFAULT, H5P_DEFAULT);
        SCHNEK_ASSERT(attribute_id >= 0, "HdfOStream::writeDataset: could not create attribute " << p.first);

        SCHNEK_H5CHECK(H5Awrite(attribute_id, info.type, info.buffer.data()));

        H5Aclose(attribute_id);
        H5Sclose(dataspace_id);
      }
    }

    SCHNEK_H5CHECK(H5Dclose(dataset));
    H5Sclose(sid);
  }

  template<typename FieldType>
  void HdfOStream::writeGrid(GridContainer<FieldType> &g) {
    typedef typename FieldType::value_type T;
    constexpr size_t rank = FieldType::Rank;

    HdfDatasetLayout<rank> layout;
    HdfPiece<T, rank> piece;
    piece.data = g.grid.getRawData();
    for (size_t i = 0; i < rank; ++i) {
      layout.globalMin[i] = g.global_min[i];
      layout.globalMax[i] = g.global_max[i];
      piece.memLo[i] = g.grid.getLo()[i];
      piece.memHi[i] = g.grid.getHi()[i];
      piece.localMin[i] = g.local_min[i];
      piece.localMax[i] = g.local_max[i];
    }

    writeDataset(layout, std::vector<HdfPiece<T, rank> >{piece});
  }

  template<typename InnerType>
  struct CopyToContainer {
      static void copy(InnerType field, GridContainer<InnerType> &container);
  };

  template<typename T, size_t rank, template<typename, size_t> class... Policies>
  struct CopyToContainer<Field<T, rank, Policies...> > {
      static void copy(Field<T, rank, Policies...> field, GridContainer<Field<T, rank, Policies...> > &container);
  };

  template<typename T, size_t rank, template<typename, size_t> class... Policies>
  inline void CopyToContainer<Field<T, rank, Policies...> >::copy(
      Field<T, rank, Policies...> field, GridContainer<Field<T, rank, Policies...> > &container
  ) {
    container.grid = field;
    container.local_min = field.getInnerLo();
    container.local_max = field.getInnerHi();
  }

  template<typename InnerType>
  inline void CopyToContainer<InnerType>::copy(InnerType field, GridContainer<InnerType> &container) {
    container.grid = field;
    container.local_min = field.getLo();
    container.local_max = field.getHi();
  }

  //------------------------------------------------------------------------------
  // HDFGridDiagnostic
  //------------------------------------------------------------------------------

  template<typename Type, class DecompositionType, class DiagnosticType>
  std::string HDFGridDiagnostic<Type, DecompositionType, DiagnosticType>::getDatasetName() {
    return "data";
  }

  template<typename Type, class DecompositionType, class DiagnosticType>
  void HDFGridDiagnostic<Type, DecompositionType, DiagnosticType>::initParameters(BlockParameters &blockPars) {
    DiagnosticType::initParameters(blockPars);
    blockPars.addParameter("field", &fieldName);
  }

  template<typename Type, class DecompositionType, class DiagnosticType>
  void HDFGridDiagnostic<Type, DecompositionType, DiagnosticType>::init() {
    if (getRegistration().id < 0) {
      this->retrieveData(fieldName, registration);
    }
  }

  template<typename Type, class DecompositionType, class DiagnosticType>
  void HDFGridDiagnostic<Type, DecompositionType, DiagnosticType>::open(const std::string &fname) {
#if defined(H5_HAVE_PARALLEL) && defined(SCHNEK_USE_HDF_PARALLEL)
    output.setCommunicator(getDecomposition().getCommunicator());
#endif
    output.open(fname.c_str());
    // set once so that repeated writes continue the `data`, `data1`, ... counter
    output.setBlockName(getDatasetName());
  }

  template<typename Type, class DecompositionType, class DiagnosticType>
  void HDFGridDiagnostic<Type, DecompositionType, DiagnosticType>::write() {
    GridRegistration reg = getRegistration();
    DecompositionType &decomposition = getDecomposition();

    HdfDatasetLayout<rank> layout;
    RangeType globalRange = decomposition.getRegistrationGlobalRange(reg);
    for (size_t i = 0; i < rank; ++i) {
      layout.globalMin[i] = globalRange.getLo()[i];
      layout.globalMax[i] = globalRange.getHi()[i];
    }

    std::vector<HdfPiece<value_type, rank> > pieces;
    auto context = decomposition.getGridContext({reg});
    context.forEach([&pieces](const RangeType &range, Type &grid) {
      HdfPiece<value_type, rank> piece;
      piece.data = grid.getRawData();
      for (size_t i = 0; i < rank; ++i) {
        piece.memLo[i] = grid.getLo()[i];
        piece.memHi[i] = grid.getHi()[i];
        piece.localMin[i] = range.getLo()[i];
        piece.localMax[i] = range.getHi()[i];
      }
      pieces.push_back(piece);
    });

    output.setAttributes(getAttributes());
    output.writeDataset(layout, pieces);
  }

  template<typename Type, class DecompositionType, class DiagnosticType>
  void HDFGridDiagnostic<Type, DecompositionType, DiagnosticType>::close() {
    output.close();
  }

  //------------------------------------------------------------------------------
  // HDFGridReader
  //------------------------------------------------------------------------------

  template<typename Type>
  void HDFGridReader<Type>::init() {
    Block::init();

    this->retrieveData(fieldName, field);

    CopyToContainer<Type>::copy(field, container);
    container.global_min = this->getGlobalMin();
    container.global_max = this->getGlobalMax();
  }

  template<typename Type>
  std::string HDFGridReader<Type>::getDatasetName() {
    return "data";
  }

  template<typename Type>
  void HDFGridReader<Type>::open() {
    input.open(fileName.c_str());
  }

  template<typename Type>
  void HDFGridReader<Type>::read() {
    input.setBlockName(this->getDatasetName());
    input.readGrid(container);
  }

  template<typename Type>
  void HDFGridReader<Type>::close() {
    input.close();
  }

  template<typename Type>
  void HDFGridReader<Type>::execute() {
    open();
    read();
    close();
  }

  template<typename Type>
  void HDFGridReader<Type>::initParameters(BlockParameters &blockPars) {
    Block::initParameters(blockPars);

    blockPars.addParameter("file", &fileName);
    blockPars.addParameter("field", &fieldName);
  }

}  // namespace schnek
