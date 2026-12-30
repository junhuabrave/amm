# The commands the factory pipeline runs (.github/workflows/factory.yml). All work locally too.
B := build/release
.PHONY: test scan package staging drill release clean

test: $(B)/amm_run
	ctest --test-dir $(B) --output-on-failure
	python3 feeds/test_feeds.py
	python3 feeds/test_trading.py

$(B)/amm_run: FORCE
	cmake -S . -B $(B) -DCMAKE_BUILD_TYPE=Release -DCMAKE_EXE_LINKER_FLAGS="-static-libstdc++ -static-libgcc"
	cmake --build $(B) -j
FORCE:

# Memory and undefined-behaviour errors in the engine; high-severity findings in the Python.
scan:
	mkdir -p build/scan
	$(CXX) -std=c++20 -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all \
	  -Iinclude -DAMM_SOURCE_DIR='"$(CURDIR)"' tests/test_all.cpp -o build/scan/amm_tests
	build/scan/amm_tests
	python3 -m venv build/scan/venv && build/scan/venv/bin/pip -q install bandit==1.9.4
	build/scan/venv/bin/bandit -q -r feeds app -lll

package: $(B)/amm_run
	scripts/release/package.sh $(B)

staging:
	scripts/release/staging.sh dist/amm.tar.gz

drill:
	scripts/release/drill.sh dist/amm.tar.gz

release:
	scripts/release/publish.sh dist/amm.tar.gz

clean:
	rm -rf build dist
