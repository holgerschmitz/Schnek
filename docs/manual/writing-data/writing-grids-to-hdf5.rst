One of the most popular file formats for writing numerical data is the
HDF5 format. This format is widely supported by visualisation tools and
can be read by many other software including Matlab and others. Schnek
supports writing data in HDF5 using parallel file output. This means
that each process in a parallel execution environment writes its own
piece of data into a single file. The ``HDFGridDiagnostic`` writes grids
that have been registered with a domain decomposition (see the section
on domain decomposition). Creating a parallel HDF5 diagnostic in Schnek
is relatively simple. First of all you need to create a class that
inherits from ``HDFGridDiagnostic`` and implements one method.

::

    typedef Field<double, 2> SimField;
    typedef MpiCartesianDomainDecomposition<2> Decomposition;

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

The ``HDFGridDiagnostic`` class takes three template arguments. The
first argument is the ``Field`` or ``Grid`` type that was registered
with the decomposition. Ghost cells of a ``Field`` are never written;
only the inner region of each local piece is output. The second argument
is the type of the domain decomposition. The third template argument
specifies whether the diagnostic should use the physical time or the
integer time step to determine when data should be written. The choices
here are ``DeltaTimeDiagnostic`` and ``IntervalDiagnostic``.

The only function that must be implemented is ``getDecomposition()``,
which returns the decomposition that owns the registered grid. The
global extent of the output is taken from the decomposition. For a grid
registered with a sub-range, the output covers only that sub-range. If
the process owns several local ranges, they are all written into a
single dataset per output. The diagnostic only stores the grid
registration and looks up the grid on every write, so it keeps working
after the decomposition has rebalanced its load.

The registration is found through the ``Block``'s ``retrieveData()``
function (see the section on `sharing data between
blocks <../simulation-blocks-and-data/sharing-data-between-blocks.html>`__)
under the name given by the ``field`` parameter. Alternatively, override
``getRegistration()`` to return the registration directly. Further
virtual functions can be overridden: ``getDatasetName()`` changes the
dataset name (default ``data``) and ``getAttributes()`` returns an
``HdfAttributes`` object whose entries are stored as attributes of the
dataset. Writing more than once into the same file creates the datasets
``data``, ``data1``, ``data2``, and so on. Once the class
has been defined it can be included in the simulation `block hierarchy
for the setup file
parser <../simulation-blocks-and-data/hierarchical-simulation-blocks.html>`__.

::

    blocks.registerBlock("Simulation").setClass<Simulation>();
    blocks.registerBlock("Diagnostic").setClass<Diagnostic>();

    blocks("Simulation").addChildren("Diagnostic");

During the initialisation of the blocks, the decomposition and the
registration of the field that should be available to the HDF5
diagnostic must be added to the ``Block`` shared data. **Note** that the
``HDFGridDiagnostic`` class retrieves the registration during the
``init()`` phase of block initialisation. This means that the
decomposition must have been initialised and the field registered before
the ``init()`` function is called. It is advisable to do this during the
``preInit()`` phase (see the `section
on block
initialisation <../simulation-blocks-and-data/the-block-initialisation-life-cycle.html>`__).

::

    decomposition.setGlobalRange(globalRange);
    decomposition.setGlobalDomain(domain);
    decomposition.init();

    GridFactory<SimField> factory(Array<bool, 2>(false, false), 1);
    fieldRegistration = decomposition.registerField(factory);

    addData("decomposition", decomposition);
    addData("field", fieldRegistration);

The decomposition creates the local grids and determines their extent.
Finally we need to call the ``DiagnosticManager`` to write out
the fields when needed.

::

    DiagnosticManager::instance().setPhysicalTime(&time);

    while (time <= simulationEndTime) {
      doSimulationStep();
      
      time += dt;
      
      DiagnosticManager::instance().execute();
    }

See the `previous section on the
``DiagnosticManager`` <../writing-data/the-diagnostic-manager.html>`__
for details. Now the diagnostic output can be controlled through the
setup file. A typical entry in the setup file for writing a field would
be the following.

::

    Diagnostic Field {
      file = "Field_#t.h5";
      field = "field";
      deltaTime = 0.2;
    }

First of all, note the ``#t`` token in the file name. This character
sequence ``#t`` will be replaced with the count of the diagnostic
output. This means that the code will end up generating output files
named

::

    Field_0.h5
    Field_1.h5
    Field_2.h5
    Field_3.h5
    Field_4.h5
    Field_5.h5

The ``field = "field";`` line specifies the field that should be
written. The string on the right hand side corresponds to the string
passed to the ``addData()`` function in the code. Usually there are
multiple data field in the code, such as the following.

::

    addData("Ex", Ex);
    addData("Ey", Ey);
    addData("Ez", Ez);

To generate HDF5 output for each field you would add separate diagnostic
blocks in the setup file.

::

    Diagnostic Ex {
      file = "Ex_#t.h5";
      field = "Ex";
      deltaTime = 0.2;
    }
    Diagnostic Ey {
      file = "Ey_#t.h5";
      field = "Ey";
      deltaTime = 0.2;
    }
    Diagnostic Ez {
      file = "Ez_#t.h5";
      field = "Ez";
      deltaTime = 0.2;
    }

Finally ``deltaTime`` specifies the physical time interval after which
an output should be generated. For ``IntervalDiagnostic`` the number of
tie steps is specified using ``interval`` which is illustrated in the
following snippet.

::

    IntervalDiagnostic Field {
      file = "Field_#t.h5";
      field = "field";
      interval = 100;
    }

A minimal example demonstrating the ``HDFGridDiagnostic`` can be
`downloaded
here <https://github.com/holgerschmitz/Schnek/blob/master/examples/example_diagnostic_hdf5.cpp>`__.
The setup file can be found
`here <https://github.com/holgerschmitz/Schnek/blob/master/examples/example_diagnostic_hdf5.setup>`__

Migrating from the old ``HDFGridDiagnostic``
--------------------------------------------

Earlier versions of ``HDFGridDiagnostic<Type, PointerType, DiagnosticType>``
retrieved a pointer to a user-owned field and required ``getGlobalMin()``
and ``getGlobalMax()``. This API has been replaced. To migrate:

* Create the grid through a domain decomposition and register it with
  ``registerField()`` instead of owning the ``Field`` yourself.
* Change the template arguments to
  ``HDFGridDiagnostic<Type, DecompositionType, DiagnosticType>`` and
  implement ``getDecomposition()``.
* Share the registration (a ``GridRegistration``) with ``addData()``
  instead of the field pointer.
* Remove ``getGlobalMin()`` and ``getGlobalMax()``; the global extent now
  comes from the decomposition.

The layout of the files is unchanged: dataset names, dimension order and
user attributes are the same as before.
