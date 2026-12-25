#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Yuri Fernandes
#
# Builds the app into dist/ from a Node tree already compiled for the console.
# PS5_NODE_SRC is that tree; see README.md for everything this needs.
set -euo pipefail
. "$(dirname "$(realpath "$0")")/env.sh"
cd "$APP"
: "${PS5_NODE_SRC:?set it to the Node source tree built with ps5-node-port}"
PS5_NODE_SRC="$(realpath "$PS5_NODE_SRC")"
SDK=$PS5_PAYLOAD_SDK; T=$SDK/target/lib; KIT=$PS5_NODE_PORT/kit; B=$APP/build
MIMALLOC=${MIMALLOC_DIR:-$KIT/third_party/mimalloc-2.5.6}
TOOL=$TEMPLATE/build/host/ps5-native-tool
for f in "$T/libc.a" "$KIT/lib/libkvm.a" "$MIMALLOC/src/static.c" "$TOOL" "$TEMPLATE/runtime/libc.prx"; do
  [ -e "$f" ] || { echo "missing: $f (see README.md)" >&2; exit 1; }
done
OUT=$PS5_NODE_SRC/out/Release
NODE_D=$(find "$OUT/.deps" -name node.d -path '*/Release/node.d' | head -1)
[ -n "$NODE_D" ] || { echo "no Node build in $OUT" >&2; exit 1; }
# The folder the makefiles call the build by, as recorded in their commands.
BUILT=${NODE_D#"$OUT/.deps"}; BUILT=${BUILT%/node.d}
mkdir -p "$B"

cc() { sh "$TEMPLATE/tooling/prospero-clang18" -O2 -Wall -Wextra -ffunction-sections -fdata-sections "$@"; }
CXX="-std=c++20 -fno-exceptions -fno-rtti"
JOBS=()
start() { "$@" & JOBS+=($!); }

for f in title-crt title-main demo_renderer; do start cc $CXX -c src/$f.cpp -o "$B/$f.o"; done
for f in title-mem title-missing title-job; do start cc -std=gnu11 -Wno-missing-field-initializers -c src/$f.c -o "$B/$f.o"; done
start cc -I "$MIMALLOC/include" -c "$KIT/src/ps5-malloc.c" -o "$B/ps5-malloc.o"
start cc -Dwrite=title_fault_write -c "$KIT/src/ps5-fault.c" -o "$B/ps5-fault.o"
# The same settings as in the kit's Makefile, which says why.
[ "$B/mimalloc.o" -nt build.sh ] || start cc -w -I "$MIMALLOC/include" -DNDEBUG -DMI_TLS_PTHREAD \
  '-DMI_PRIM_THREAD_ID=(uintptr_t)pthread_self' -DMI_MAX_ALIGN_SIZE=32 \
  '-DMI_DEFAULT_ARENA_RESERVE=256L*1024L' -DMI_DEFAULT_ARENA_EAGER_COMMIT=0 \
  -c "$MIMALLOC/src/static.c" -o "$B/mimalloc.o"

# imports.txt: the console's functions the app uses. Naming each one in a
# table keeps it among the program's imports.
awk 'BEGIN { print "struct title_import { const char *name; const void *address; };" }
  { print "extern char x" NR "[] __asm__(\"" $1 "\");"; t = t "{\"" $1 "\", x" NR "},\n" }
  END { print "const struct title_import title_imports[] = {" t "{0, 0}};" }' imports.txt > "$B/imports.c"
start cc -w -c "$B/imports.c" -o "$B/imports.o"

# The SDK's C library without the parts a title must not use: they make
# system calls directly, or the console's own modules have them.
libc_parts() {
  local parts; parts=$(mktemp -d)
  (cd "$parts" && "$SDK/bin/llvm-ar" x "$T/libc.a" &&
    rm -f syscalls.o mman.o mount.o dlfcn.o isatty.o "$B/libctitle.a" &&
    "$SDK/bin/llvm-ar" rcs "$B/libctitle.a" *.o)
  rm -r "$parts"
}
[ "$B/libctitle.a" -nt build.sh ] || start libc_parts

# again OBJECT OUTPUT FLAGS...: compiles one of Node's files once more, with
# the command its makefiles recorded, for the app.
again() {
  local o=$1 to=$2 cmd; shift 2
  cmd=$(sed -n "s/^cmd_[^ ]*$(basename "$o" .o)\.o := //p" "$OUT/.deps$BUILT/$o.d")
  [ -n "$cmd" ] || { echo "no command for $o" >&2; return 1; }
  cmd=${cmd/"-o $BUILT/$o"/"-o '$to'"}
  (cd "$PS5_NODE_SRC/out" && eval "$cmd $* -MF /dev/null")
}
ISOLATE=obj.target/v8_base_without_compiler/deps/v8/src/execution/isolate.o
ISOLATE_CC=$PS5_NODE_SRC/deps/v8/src/execution/isolate.cc
grep -q PS5_TITLE "$ISOLATE_CC" || { echo "$ISOLATE_CC: apply the current patch of ps5-node-port" >&2; exit 1; }
[ "$B/node_main.o" -nt src/title-args.h ] || start again obj.target/node/src/node_main.o "$B/node_main.o" \
  "'-DPS5_NODE_ARGS_FILE=title_args_file()'" -include "'$APP/src/title-args.h'"
[ "$B/isolate.o" -nt "$ISOLATE_CC" ] || start again "$ISOLATE" "$B/isolate.o" -DPS5_TITLE
# V8's ready-made routines, as plain data: src/title-main.cpp copies them.
start objcopy --rename-section .text=.rodata.v8_embedded,alloc,load,readonly,data,contents \
  "$OUT/obj.target/v8_snapshot/geni/embedded.o" "$B/embedded.o"
for j in "${JOBS[@]}"; do wait "$j"; done

WRAP=()
for n in mmap munmap mprotect madvise malloc calloc realloc free posix_memalign aligned_alloc malloc_usable_size \
  exit _exit _Exit abort fcntl printf vprintf puts putchar chdir getcwd realpath access chmod mkdir stat lstat \
  utimes fopen opendir fdopendir readdir closedir remove rmdir unlink rename open ioctl write writev read fstat \
  close isatty uv_guess_handle uv_pipe_open uv_tcp_open; do WRAP+=(--wrap=$n); done

# The three changed objects take the place of the originals, two of which
# are inside archives.
INPUTS=$(bash inputs.sh "$NODE_D" \
  | awk '/libv8_(base_without_compiler|snapshot)\.a$/ { if (!seen[$0]++) { while (("ar t " $0) | getline m) print m } ; next } 1' \
  | sed "s#.*/node/src/node_main\.o#$B/node_main.o#; s#.*/src/execution/isolate\.o#$B/isolate.o#; s#.*/geni/embedded\.o#$B/embedded.o#")
for o in node_main isolate embedded; do
  [ "$(grep -cxF "$B/$o.o" <<<"$INPUTS")" = 1 ] || { echo "$o.o does not take the place of Node's" >&2; exit 1; }
done
OWN=(); for o in title-crt title-main demo_renderer title-mem title-missing title-job ps5-malloc mimalloc ps5-fault imports; do OWN+=("$B/$o.o"); done
"$SDK/bin/prospero-lld" -T title.ld --eh-frame-hdr -e _start --error-limit=0 --gc-sections -z nodynamic-undefined-weak \
  --version-script title.map -Map="$B/title.map" -L "$T" -L "$KIT/lib" "${WRAP[@]}" -o "$B/llvm.elf" "${OWN[@]}" \
  $INPUTS --start-group "$T/libc++.a" "$T/libc++abi.a" "$T/libunwind.a" "$B/libctitle.a" --end-group \
  --as-needed "$T/libkernel.so" "$T/libSceLibcInternal.so" "$T/libSceNet.so" "$T/libSceSystemService.so" "$T/libSceVideoOut.so"

# The numbers are the template's (tools/build.sh).
"$TOOL" link --in "$B/llvm.elf" --out "$B/eboot.elf" --stub-dir "$T" --module-sdk 0x02000009 \
  --companion-sdk 0x08050001 --file-name eboot.elf
D=$APP/dist/$ID; mkdir -p "$D/sce_sys" "$D/sce_module"
"$TOOL" self --sign --in "$B/eboot.elf" --out "$D/eboot.bin" --magic 0x1D3D154F
cp "$TEMPLATE/runtime/libc.prx" "$D/sce_module/"
cp "$TEMPLATE"/sce_sys/{icon0.png,pic0.dds,pic1.dds,snd0.at9} "$D/sce_sys/"
python3 - "$TEMPLATE/sce_sys/param.json" "$D/sce_sys/param.json" "$ID" <<'P'
import json, sys
source, target, title = sys.argv[1:]
param = json.load(open(source))
param.update(titleId=title, conceptId=title[4:], attribute3=4194304,
             contentId="UP9000-%s_00-PS5WORKERPROBE00" % title,
             kernel={"flexibleMemorySize": 512 << 20})
param["localizedParameters"]["en-US"]["titleName"] = "PS5 Worker"
json.dump(param, open(target, "w"), indent=2)
P
python3 segments.py "$D/eboot.bin"
echo "built $D"
