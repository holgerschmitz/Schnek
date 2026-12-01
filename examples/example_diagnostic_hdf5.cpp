/*
 * example_diagnostic_hdf5.cpp
 *
 *  Created on: 17 Jan 2017
 *      Author: Holger Schmitz
 *       Email: holger@notjustphysics.com
 */

#ifdef SCHNEK_HAVE_HDF5

#include "../src/grid.hpp"
#include "../src/diagnostic/diagnostic.hpp"
#include "../src/diagnostic/hdfdiagnostic.hpp"
#include "../src/decomposition/mpi_cartesian_decomposition.hpp"

#include "../src/grid/arrayexpression.hpp"
#include "../src/parser.hpp"
#include "../src/variables/block.hpp"
#include <cmath>
#include <fstream>
#include <iostream>

using namespace schnek;

typedef Field<double, 2> SimField;
typedef MpiCartesianDomainDecomposition<2> Decomposition;
typedef Decomposition::RangeType RangeType;

const int N = 400;
double dx = 2.0 / N;
double dt = 1e-3;

/**
 * The diagnostic needs the decomposition and the grid registration. Both are published by the
 * simulation block with `addData` and retrieved here. The global extent of the output is taken
 * from the decomposition, so no `getGlobalMin()`/`getGlobalMax()` is needed.
 */
class Diagnostic : public HDFGridDiagnostic<SimField, Decomposition, DeltaTimeDiagnostic>
{
  public:
    void init() {
      retrieveData("decomposition", decomposition);
      HDFGridDiagnostic<SimField, Decomposition, DeltaTimeDiagnostic>::init();
    }

  protected:
    Decomposition &getDecomposition() { return *decomposition; }

  private:
    Decomposition *decomposition;
};

class Simulation : public Block
{
  private:
    Decomposition decomposition;
    GridRegistration fieldRegistration;

  public:
    void preInit();
    void runSimulation();
};

void Simulation::preInit() {
  RangeType globalRange(Array<ptrdiff_t, 2>(0, 0), Array<ptrdiff_t, 2>(N, N));
  Range<double, 2> domain(Array<double, 2>(-1.0, -1.0), Array<double, 2>(1.0, 1.0));

  decomposition.setGlobalRange(globalRange);
  decomposition.setGlobalDomain(domain);
  decomposition.init();

  GridFactory<SimField> factory(Array<bool, 2>(false, false), 1);
  fieldRegistration = decomposition.registerField(factory);

  addData("decomposition", decomposition);
  addData("field", fieldRegistration);
}

void Simulation::runSimulation() {
  double time = 0.0;

  DiagnosticManager::instance().setPhysicalTime(&time);

  decomposition.getGridContext({fieldRegistration}).forEach([&](const RangeType &range, SimField &field) {
    for (ptrdiff_t i = range.getLo()[0]; i <= range.getHi()[0]; ++i)
      for (ptrdiff_t j = range.getLo()[1]; j <= range.getHi()[1]; ++j) {
        double x = field.indexToPosition(0, i);
        double y = field.indexToPosition(1, j);
        field(i, j) = exp(-25 * (x * x + y * y));
      }
  });

  decomposition.exchange(fieldRegistration);

  DiagnosticManager::instance().execute();

  for (int t = 0; t < 1000; ++t) {
    decomposition.getGridContext({fieldRegistration}).forEach([&](const RangeType &range, SimField &field) {
      for (ptrdiff_t i = range.getLo()[0]; i <= range.getHi()[0]; ++i)
        for (ptrdiff_t j = range.getLo()[1]; j <= range.getHi()[1]; ++j)
          field(i, j) = field(i, j)
              + dt * (field(i - 1, j) + field(i + 1, j) + field(i, j - 1) + field(i, j + 1) - 4 * field(i, j));
    });

    decomposition.exchange(fieldRegistration);

    time += dt;
    DiagnosticManager::instance().execute();
  }
}

int main(int argc, char **argv)
{
  MPI_Init(&argc, &argv);

  BlockClasses blocks;

  blocks.registerBlock("Simulation").setClass<Simulation>();
  blocks.registerBlock("Diagnostic").setClass<Diagnostic>();

  blocks("Simulation").addChildren("Diagnostic");

  std::ifstream in("example_diagnostic_hdf5.setup");
  Simulation *mysim;
  try
  {
    Parser P("simulation", "Simulation", blocks);
    registerCMath(P.getFunctionRegistry());
    pBlock application = P.parse(in);

    mysim = dynamic_cast<Simulation*>(application.get());
    mysim->initAll();
  }
  catch (ParserError &e)
  {
    std::cerr << "Parse error in " << e.getFilename() << " at line " << e.getLine() << ": "<< e.message << std::endl;
    exit(-1);
  }
  catch (EvaluationException &e)
  {
    std::cerr << "Evaluation Error: " << e.getMessage() << std::endl;
    exit(-1);
  }
  mysim->runSimulation();

  MPI_Finalize();
}

#else // SCHNEK_HAVE_HDF5

int main(int argc, char **argv)
{
}

#endif // SCHNEK_HAVE_HDF5
