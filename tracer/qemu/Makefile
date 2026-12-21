# Optional tools. Building the simulator itself requires neither QEMU nor Capstone.
.PHONY: all plugin converter inspector test e2e clean
all: plugin converter

plugin:
	$(MAKE) -C plugin

inspector:
	$(MAKE) -C plugin inspector

converter:
	$(MAKE) -C converter

# Keep the reader check tied to the actual simulator record, not a second
# handwritten set of offsets in the test.
tests/check_v2: tests/check_v2.cc ../../inc/trace_instruction.h ../../inc/util/detect.h
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -std=c++17 -I../../inc -o $@ $< $(LDFLAGS)

test: converter tests/check_v2
	$(MAKE) -C converter test
	python3 tests/test_trace.py

e2e:
	bash converter/tests/run_e2e.sh

clean:
	$(MAKE) -C converter clean
	$(MAKE) -C plugin clean
	$(RM) tests/check_v2
