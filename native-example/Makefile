.PHONY: all test_minimal bench

all test_minimal:
	bash ./test.sh

bench:
	cd .. && ./build.sh build && python3 benchmarks/run.py
