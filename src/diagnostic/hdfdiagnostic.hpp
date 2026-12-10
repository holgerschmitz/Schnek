/*
 * hdfdiagnostic.hpp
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
 */

#ifndef SCHNEK_HDFDIAGNOSTIC_HPP_
#define SCHNEK_HDFDIAGNOSTIC_HPP_

#include "../schnek_config.hpp"
#ifdef SCHNEK_HAVE_HDF5

#include <hdf5.h>

#include <memory>

#include "../decomposition/detail/grid_factory.hpp"
#include "../grid/grid.hpp"
#include "diagnostic.hpp"

#if defined(H5_HAVE_PARALLEL) && defined(SCHNEK_USE_HDF_PARALLEL)
#include <mpi.h>
#endif

#include <map>
#include <string>
#include <vector>

#include "../util/exceptions.hpp"

/// Throw a schnek exception if an HDF5 call returns a negative value
#define SCHNEK_H5CHECK(expr)                                           \
  {                                                                    \
    const auto _schnek_h5_ret = (expr);                                \
    SCHNEK_ASSERT(_schnek_h5_ret >= 0, "HDF5 call failed: " << #expr); \
  }

namespace schnek {

  template<typename TYPE>
  struct H5DataType {
      static const hid_t type;
  };

  /**
   * A container type for grids that are being passed to the HDFGridDiagnostic
   */
  template<typename FieldType>
  struct GridContainer {
      /// The pointer to the grid
      FieldType grid;

      /// The global minimum coordinate
      typename FieldType::IndexType global_min;

      /// The global maximum coordinate
      typename FieldType::IndexType global_max;

      /// The local minimum coordinate
      typename FieldType::IndexType local_min;

      /// The local maximum coordinate
      typename FieldType::IndexType local_max;
  };

  /**
   * Description of the global extent of a dataset (inclusive limits).
   */
  template<size_t rank>
  struct HdfDatasetLayout {
      Array<ptrdiff_t, rank> globalMin;
      Array<ptrdiff_t, rank> globalMax;
  };

  /**
   * One local contribution to a dataset (inclusive limits).
   */
  template<typename T, size_t rank>
  struct HdfPiece {
      /// host pointer to the first element of the buffer
      const T *data;
      /// allocated extent of the buffer
      Array<ptrdiff_t, rank> memLo, memHi;
      /// owned (non-ghost) region to be written
      Array<ptrdiff_t, rank> localMin, localMax;
  };

  /**
   * HDF5 attributes to a data set
   *
   * Attributes can contain numerical values indexed by name
   */
  struct HdfAttributes {
      friend class HdfOStream;

    private:
      struct Info {
          hid_t type;
          hsize_t dims;
          /// copy of the attribute values
          std::vector<char> buffer;
      };
      typedef std::shared_ptr<Info> pInfo;

      std::map<std::string, pInfo> attributes;

    public:
      /**
       * Set a value on the dataset's attributes
       *
       * @param name   the name of the attribute
       * @param value  the value to be stored
       */
      template<typename T>
      void set(std::string name, const T *value, hsize_t dims = 1);

      /**
       * Set a value on the dataset's attributes
       *
       * @param name   the name of the attribute
       * @param value  the value to be stored
       */
      template<typename T>
      void set(std::string name, const T &value, hsize_t dims = 1);
  };

  typedef std::shared_ptr<HdfAttributes> pHdfAttributes;

  /** @brief IO class for handling HDF files
   *
   * This is the abstract base class for HDF-IO- classes.
   * Implements the basic operations on HdfStreams as virtual methods.
   */
  class HdfStream {
    protected:
      /// HDF5 File id
      hid_t file_id;

      /// HDF5 Error status
      herr_t status;

      /// name of the datablock to be read or written
      std::string blockname;

      /// any attributes attached to the data
      pHdfAttributes attributes;

      /// counter for the sets with a given blockname read from or written to the file
      int sets_count;

      /// Specifies if the stream is active in this process (in case of parallel execution)
      bool active;
      bool activeModified;

    public:
      /// constructor
      HdfStream();
      /// copy constructur
      HdfStream(const HdfStream &);
      /// destructor
      virtual ~HdfStream();

      /// open  file
      virtual int open(const char *) = 0;

      /// close file
      virtual void close();

      /// return true=1 if data are still available
      virtual bool good() const;

      /// set the name of the data block
      void setBlockName(std::string blockname_);

      /// set the attributes
      void setAttributes(pHdfAttributes attributes_);

      /// assign
      HdfStream &operator=(const HdfStream &);

      void setActive(bool active_) {
        active = active_;
        activeModified = true;
      }

#if defined(H5_HAVE_PARALLEL) && defined(SCHNEK_USE_HDF_PARALLEL)
      /**
       * Set the communicator spanning all processes taking part in the file access.
       * The default is `MPI_COMM_WORLD`. Must be called before the file is opened.
       */
      void setCommunicator(MPI_Comm comm) {
        freeActiveComm();
        baseComm = comm;
        baseCommSet = true;
        commSet = false;
        activeModified = true;
      }
#endif

    protected:
      std::string getNextBlockName();

#if defined(H5_HAVE_PARALLEL) && defined(SCHNEK_USE_HDF_PARALLEL)
      void makeMPIGroup();
      void freeActiveComm();

      /// communicator used for the file access (the active subset of baseComm)
      MPI_Comm mpiComm;
      bool commSet;
      /// communicator of all participating processes
      MPI_Comm baseComm;
      bool baseCommSet;
      /// true if mpiComm was created by this stream and must be freed
      bool ownsComm;
#endif
  };

  /** @brief Input stream for HDF files */
  class HdfIStream : public HdfStream {
    private:
      hid_t dxpl_id;

    public:
      /// constructor
      HdfIStream();

      /// copy constructor */
      HdfIStream(const HdfIStream &);

      /// constructor, opens HDF file "fname", selects first dataset
      HdfIStream(const char *fname);

      /// opens HDF file "fname", selects first dataset
      int open(const char *);

      /// stream input operator for a schnek::Matrix
      template<typename FieldType>
      void readGrid(GridContainer<FieldType> &g);
  };

  /** @brief output stream for HDF files */
  class HdfOStream : public HdfStream {
    private:
      hid_t dxpl_id;
#if defined(H5_HAVE_PARALLEL) && defined(SCHNEK_USE_HDF_PARALLEL)
      MPI_Info mpi_info;
#endif
      hid_t plist_id;
      bool initialised;

    public:
      /// constructor
      HdfOStream();

      /// copy constructor
      HdfOStream(const HdfOStream &);

      /// constructor, opens HDF file "fname"
      HdfOStream(const char *fname);

      /// open file
      int open(const char *);

      /**
       * Write one dataset made up of any number of local pieces.
       *
       * This must be called by all active processes. Processes with fewer
       * pieces than others (or none) take part in the collective writes with
       * empty selections.
       */
      template<typename T, size_t rank>
      void writeDataset(const HdfDatasetLayout<rank> &layout, const std::vector<HdfPiece<T, rank> > &pieces);

      /// Write a grid as a single piece (kept for the reader until it is migrated)
      template<typename FieldType>
      void writeGrid(GridContainer<FieldType> &g);
  };
  /**
   * Abstract diagnostic class for writing a grid registered with a domain decomposition
   * into an HDF5 data file.
   *
   * All local pieces of the registration are written into a single dataset per call to `write`.
   * The global extent is taken from the decomposition. Only the registration id is stored, so
   * the diagnostic stays valid after the decomposition has rebalanced its load.
   *
   * @tparam Type               the grid type of the registration
   * @tparam DecompositionType  the domain decomposition type
   * @tparam DiagnosticType     the diagnostic base class
   */
  template<typename Type, class DecompositionType, class DiagnosticType = IntervalDiagnostic>
  class HDFGridDiagnostic : public DiagnosticType {
    public:
      typedef typename Type::IndexType IndexType;
      typedef typename Type::value_type value_type;
      typedef typename DecompositionType::RangeType RangeType;
      static constexpr size_t rank = Type::Rank;

    protected:
      HdfOStream output;
      /// The name of the registered grid, used to look up the registration
      std::string fieldName;
      GridRegistration registration;

    protected:
      /// Block parameter initialisation
      void initParameters(BlockParameters &);

      /// Block initialisation
      void init();

      /// Open the output file
      void open(const std::string &);
      /// Write into the output file
      void write();
      /// Close the output file
      void close();

      /// Get the domain decomposition
      virtual DecompositionType &getDecomposition() = 0;

      /**
       * Get the registration to write.
       *
       * The default returns the registration retrieved from the block variables under the
       * name given by the `field` parameter. Override this to supply the registration directly.
       */
      virtual GridRegistration getRegistration() { return registration; }

      /**
       * Get the name of the data set in the HDF file
       *
       * @return  the field name `data`
       */
      virtual std::string getDatasetName();

      /**
       * Get the attributes to be stored with the dataset.
       *
       * Override this to store additional attributes with the dataset
       *
       * @return  an empty attributes set
       */
      virtual pHdfAttributes getAttributes() { return std::make_shared<HdfAttributes>(); };

    public:
      HDFGridDiagnostic() = default;
      virtual ~HDFGridDiagnostic() { output.close(); }
  };

  /**
   * Reader for HDF grid data
   *
   * An interface that
   */
  template<typename Type>
  class HDFGridReader : public Block {
    public:
      typedef typename Type::IndexType IndexType;

    protected:
      /// The HDF output stream
      HdfIStream input;
      /// The container for the grid holding additional data
      GridContainer<Type> container;
      /// The field that the data will be read into
      Type field;
      /// The name of the field to read the data into
      std::string fieldName;
      /// The name of the file to read the data from
      std::string fileName;

    public:
      /// Default constructor
      HDFGridReader();
      /// Virtual destructor
      virtual ~HDFGridReader() {}

    protected:
      /// Open the input file
      void open();

      /// Read from the input file
      void read();

      /// Close the output file
      void close();

      /**
       * Run the grid reader
       *
       * This will open the file, read the data and close the file again.
       *
       * This method needs to be run after the block has been initialised during
       * the `init` lifecycle stage.
       */
      void execute();

      /// Block inititialisation
      void init();

      /// Get the global minimum of the simulation bounds
      virtual IndexType getGlobalMin() = 0;

      /// Get the global maximum of the simulation bounds
      virtual IndexType getGlobalMax() = 0;

      /**
       * Get the name of the data set in the HDF file
       *
       * @return  the field name `data`
       */
      virtual std::string getDatasetName();

      /// Block callback to initialise the parameters
      void initParameters(BlockParameters &blockPars);
  };

}  // namespace schnek

#include "hdfdiagnostic.t"

#endif

#endif  // SCHNEK_HDFDIAGNOSTIC_HPP_
