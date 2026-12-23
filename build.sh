# Builds DlssTextureFix and runs all its tests, on the real NVIDIA driver. Needs Git Bash and Visual Studio 2022.
CM=$(command -v cmake || ls -d "/c/Program Files/Microsoft Visual Studio/2022/"*/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe 2>/dev/null | head -1)
[ -n "$CM" ] || { echo "CMake was not found"; exit 1; }
cd "$(dirname "$0")" || exit 1
"$CM" -S src -B build -G "Visual Studio 17 2022" -A x64 > build-configure.log 2>&1 || { tail -30 build-configure.log; exit 1; }
"$CM" --build build --config Release -j 2 -- -v:m -nologo > build.log 2>&1 || { grep -i 'error' build.log | cut -c1-240 | head; exit 1; }
grep -i 'warning' build.log | cut -c1-240 | head
cd build/out || exit 1
bad=0
for mode in skse rules threads half legacy renumber unknown real; do
  echo "== $mode"; timeout 40 ./fix_test.exe $mode || bad=1
  if [ -f "fix_test-$mode.log" ]; then head -20 "fix_test-$mode.log" | sed 's/^/   log: /'; fi
done
exit $bad
