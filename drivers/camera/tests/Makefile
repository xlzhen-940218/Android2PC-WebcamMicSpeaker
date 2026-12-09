CXX ?= xcrun clang++
CXXFLAGS ?= -fobjc-arc -I../src

.PHONY: all clean
all: shm_test shm_test_nohost
	./shm_test
	./shm_test_nohost

shm_test: shm_test.mm ../src/FrameSource.mm
	$(CXX) $(CXXFLAGS) $^ -framework Foundation -framework CoreVideo -o $@

shm_test_nohost: shm_test.mm ../src/FrameSource.mm
	$(CXX) $(CXXFLAGS) -DVC_SHM_PATH='"/tmp/does-not-exist.shm"' $^ -framework Foundation -framework CoreVideo -o $@

clean:
	rm -f shm_test shm_test_nohost
