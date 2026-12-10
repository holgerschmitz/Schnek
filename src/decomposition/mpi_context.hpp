/*
 * mpi_context.hpp
 *
 *  Created on: 25 Sep 2020
 *  Author: Holger Schmitz (holger@notjustphysics.com)
 */

#ifndef SCHNEK_DECOMPOSITION_MPI_CONTEXT_HPP_
#define SCHNEK_DECOMPOSITION_MPI_CONTEXT_HPP_

#include "../schnek_config.hpp"

#ifdef SCHNEK_HAVE_MPI

#include <mpi.h>

namespace schnek {

  /**
   * Wrapper around MPI functions
   *
   * Use this wrapper to access any MPI functions to allow unit testing
   */
  class MpiContext {
    public:
      virtual ~MpiContext() {}
      virtual MPI_Comm getCommWorld() = 0;
      virtual int MPI_Finalized(int *flag) = 0;
      virtual int MPI_Comm_size(MPI_Comm comm, int *commSize) = 0;
      virtual int MPI_Comm_rank(MPI_Comm comm, int *rank) = 0;
      virtual int MPI_Cart_create(
          MPI_Comm comm_old, int ndims, const int dims[], const int periods[], int reorder, MPI_Comm *comm_cart
      ) = 0;
      virtual int MPI_Cart_coords(MPI_Comm comm, int rank, int maxdims, int coords[]) = 0;
      virtual int MPI_Cart_shift(MPI_Comm comm, int direction, int disp, int *rank_source, int *rank_dest) = 0;
      virtual int MPI_Sendrecv(
          const void *sendbuf,
          int sendcount,
          MPI_Datatype sendtype,
          int dest,
          int sendtag,
          void *recvbuf,
          int recvcount,
          MPI_Datatype recvtype,
          int source,
          int recvtag,
          MPI_Comm comm,
          MPI_Status *status
      ) = 0;
      virtual int MPI_Allreduce(
          const void *sendbuf, void *recvbuf, int count, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm
      ) = 0;
      virtual int MPI_Bcast(void *buffer, int count, MPI_Datatype datatype, int root, MPI_Comm comm) = 0;
      virtual int MPI_Isend(
          const void *buf, int count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Request *request
      ) = 0;
      virtual int MPI_Irecv(
          void *buf, int count, MPI_Datatype datatype, int source, int tag, MPI_Comm comm, MPI_Request *request
      ) = 0;
      virtual int MPI_Waitall(int count, MPI_Request array_of_requests[], MPI_Status array_of_statuses[]) = 0;
      virtual int MPI_Cart_rank(MPI_Comm comm, const int coords[], int *rank) = 0;
      virtual int MPI_Cart_sub(MPI_Comm comm, const int remain_dims[], MPI_Comm *newcomm) = 0;
      virtual int MPI_Comm_split(MPI_Comm comm, int color, int key, MPI_Comm *newcomm) = 0;
      virtual int MPI_Exscan(
          const void *sendbuf, void *recvbuf, int count, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm
      ) = 0;
      virtual int MPI_Comm_free(MPI_Comm *comm) = 0;
  };

  /**
   * Implementation of the MPI context that calls the real MPI functions
   */
  class MpiContextImpl : public MpiContext {
    private:
      MPI_Comm commWorld;

    public:
      MpiContextImpl(MPI_Comm commWorld);
      MPI_Comm getCommWorld();
      int MPI_Finalized(int *flag);
      int MPI_Comm_size(MPI_Comm comm, int *commSize);
      int MPI_Comm_rank(MPI_Comm comm, int *rank);
      int MPI_Cart_create(
          MPI_Comm comm_old, int ndims, const int dims[], const int periods[], int reorder, MPI_Comm *comm_cart
      );
      int MPI_Cart_coords(MPI_Comm comm, int rank, int maxdims, int coords[]);
      int MPI_Cart_shift(MPI_Comm comm, int direction, int disp, int *rank_source, int *rank_dest);
      int MPI_Sendrecv(
          const void *sendbuf,
          int sendcount,
          MPI_Datatype sendtype,
          int dest,
          int sendtag,
          void *recvbuf,
          int recvcount,
          MPI_Datatype recvtype,
          int source,
          int recvtag,
          MPI_Comm comm,
          MPI_Status *status
      );
      int MPI_Allreduce(const void *sendbuf, void *recvbuf, int count, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm);
      int MPI_Bcast(void *buffer, int count, MPI_Datatype datatype, int root, MPI_Comm comm);
      int MPI_Isend(
          const void *buf, int count, MPI_Datatype datatype, int dest, int tag, MPI_Comm comm, MPI_Request *request
      );
      int MPI_Irecv(
          void *buf, int count, MPI_Datatype datatype, int source, int tag, MPI_Comm comm, MPI_Request *request
      );
      int MPI_Waitall(int count, MPI_Request array_of_requests[], MPI_Status array_of_statuses[]);
      int MPI_Cart_rank(MPI_Comm comm, const int coords[], int *rank);
      int MPI_Cart_sub(MPI_Comm comm, const int remain_dims[], MPI_Comm *newcomm);
      int MPI_Comm_split(MPI_Comm comm, int color, int key, MPI_Comm *newcomm);
      int MPI_Exscan(const void *sendbuf, void *recvbuf, int count, MPI_Datatype datatype, MPI_Op op, MPI_Comm comm);
      int MPI_Comm_free(MPI_Comm *comm);
  };

  namespace detail {
    extern MpiContextImpl mpiContextImpl;
  }

}  // namespace schnek

#endif

#endif /* SCHNEK_DECOMPOSITION_MPI_CONTEXT_HPP_ */
