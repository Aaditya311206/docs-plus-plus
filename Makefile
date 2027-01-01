CC = gcc
CFLAGS = -std=c17 -Wall -Wextra -Wpedantic -Werror -O2 -g -pthread
LDLIBS = -pthread
PYTHON = python3
ifeq ($(OS),Windows_NT)
LDLIBS += -lws2_32 -lbcrypt
EXT = .exe
PYTHON = python
PTHREAD_RUNTIME = bin/libwinpthread-1.dll
endif
PROGRAMS = nameserver storage client
all: $(addprefix bin/,$(addsuffix $(EXT),$(PROGRAMS)))
all: bin/common_tests$(EXT) $(PTHREAD_RUNTIME)
bin:
	mkdir -p bin
ifeq ($(OS),Windows_NT)
bin/libwinpthread-1.dll: | bin
	$(PYTHON) -c "from pathlib import Path; import shutil; shutil.copy2(Path(shutil.which(r'$(CC)')).with_name('libwinpthread-1.dll'), r'$@')"
endif
bin/%$(EXT): src/%.c src/common.c src/common.h | bin
	$(CC) $(CFLAGS) src/common.c $< -o $@ $(LDLIBS)
bin/storage$(EXT): src/replica_storage.inc
bin/nameserver$(EXT): src/nameserver.c src/isolated_exec.c src/common.c src/common.h src/isolated_exec.h src/access_requests.inc src/acl_nm.inc src/folders.inc src/replica_nm.inc | bin
	$(CC) $(CFLAGS) src/common.c src/isolated_exec.c src/nameserver.c -o $@ $(LDLIBS)
bin/common_tests$(EXT): tests/common_tests.c src/common.c src/common.h | bin
	$(CC) $(CFLAGS) src/common.c $< -o $@ $(LDLIBS)
test: all
	cd tests && $(PYTHON) -B -m unittest -v integration reliability
demo: all
	$(PYTHON) -B demo.py
clean:
	$(PYTHON) -c "from pathlib import Path; [Path(p).unlink(missing_ok=True) for p in r'$(addprefix bin/,$(addsuffix $(EXT),$(PROGRAMS) common_tests)) $(PTHREAD_RUNTIME)'.split()]"
.PHONY: all clean test demo
