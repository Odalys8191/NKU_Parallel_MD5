CXX ?= g++
MPICXX ?= mpicxx
CXXFLAGS ?= -O2 -std=c++17
LDFLAGS ?=

SERIAL_BIN ?= main
MPI_BIN ?= guess_mpi
MPI_PT_BIN ?= guess_mpi_pt
CORRECTNESS_BIN ?= correctness_check

COMMON_SRCS := train.cpp guessing.cpp md5.cpp
COMMON_HDRS := PCFG.h md5.h

.PHONY: all serial mpi mpi-pt correctness clean

all: serial

serial: $(SERIAL_BIN)

$(SERIAL_BIN): main.cpp $(COMMON_SRCS) $(COMMON_HDRS)
	$(CXX) $(CXXFLAGS) main.cpp $(COMMON_SRCS) -o $@ $(LDFLAGS)

mpi: $(MPI_BIN)

$(MPI_BIN): main_mpi.cpp $(COMMON_SRCS) $(COMMON_HDRS)
	$(MPICXX) $(CXXFLAGS) main_mpi.cpp $(COMMON_SRCS) -o $@ $(LDFLAGS)

mpi-pt: $(MPI_PT_BIN)

$(MPI_PT_BIN): main_mpi.cpp $(COMMON_SRCS) $(COMMON_HDRS)
	$(MPICXX) $(CXXFLAGS) -DMPI_DEFAULT_PT_MODE main_mpi.cpp $(COMMON_SRCS) -o $@ $(LDFLAGS)

correctness: $(CORRECTNESS_BIN)

$(CORRECTNESS_BIN): correctness.cpp md5.cpp $(COMMON_HDRS)
	$(CXX) $(CXXFLAGS) correctness.cpp md5.cpp -o $@ $(LDFLAGS)

clean:
	rm -f $(SERIAL_BIN) $(MPI_BIN) $(MPI_PT_BIN) $(CORRECTNESS_BIN) correctness
