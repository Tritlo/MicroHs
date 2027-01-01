#!/bin/sh
# The tests of the JIT for WebAssembly, under node:
#   sh jitwasm.sh 'MHS' TEST[:RTSFLAGS] ...
# Each TEST is built twice: with emscripten (the interpreter) and with
# emscripten_jit.  Both must exit with 0, the outputs must be the same, and
# +RTS -v of the JIT build must count calls of compiled code.  If TEST.jitref
# exists, it has the counts that +RTS -v must report: "compiled N" (functions
# compiled), "declined N" (calls of compile that returned the original node),
# "kept N" (functions that the back end kept as their graph inside a
# compilation), and "rejected N" (modules rejected at load).  Lines that start with '#' are
# comments; they give the reason for each decline.  So a function that falls
# back to the interpreter fails the test, although its output stays the same.
# With JITGC only the rejected count is checked: the collector reduces the
# graph, and compile can then find a partial application of a primitive where
# it found a function (plus1 and inc3 of JitCompile, (+ k)), so the numbers
# compiled and declined depend on when the collections occur.
# RTSFLAGS ('+' between two flags) are given to the JIT build only, e.g.
# JitWasm:-H40k.  With JITGC=1 the JIT build also runs with +RTS -jgc
# (collections at the helper calls of compiled code, see eval.c), and with
# JITGCN=N also set, with +RTS -jgcN.
mhs=$1
shift
fail=0
for spec in "$@"; do
  t=${spec%%:*}
  fl=$(echo "${spec#$t}" | sed -e 's/^://' -e 's/+/ /g')
  if [ -n "$JITGC" ]; then fl="$fl -jgc$JITGCN"; fi
  $mhs -temscripten $t -o$t-int.js > /dev/null && \
  $mhs -temscripten_jit $t -o$t-jit.js > /dev/null || { echo "$t: does not build"; fail=1; continue; }
  node $t-int.js > $t.jwint 2>&1
  rcint=$?
  node $t-jit.js +RTS -v $fl -RTS > $t.jwjit 2>&1
  rcjit=$?
  grep -v '^ ' $t.jwjit > $t.jwout
  calls=$(grep 'calls of compiled code' $t.jwjit | sed -e 's/^ *//' -e 's/ calls.*//' -e 's/,//g')
  if [ $rcint -ne 0 ] || [ $rcjit -ne 0 ]; then
    echo "$t: exit status $rcint without the JIT, $rcjit with it"; fail=1
  elif ! diff $t.jwint $t.jwout > $t.jwdiff; then
    echo "$t: the output differs from the interpreter's, see $t.jwdiff"; fail=1
  elif [ -z "$calls" ] || [ "$calls" -eq 0 ]; then
    echo "$t: no compiled code ran"; fail=1
  elif [ -f $t.jitref ] && grep -v '^#' $t.jitref | grep "${JITGC:+^rejected}" > $t.jwref && \
       ! sed -n -e 's/^ *\([0-9,]*\) functions compiled.*/compiled \1/p' \
         -e 's/^ *\([0-9,]*\) compilations declined.*/declined \1/p' \
         -e 's/^ *\([0-9,]*\) functions kept as their graph.*/kept \1/p' \
         -e 's/^ *\([0-9,]*\) modules rejected.*/rejected \1/p' $t.jwjit | tr -d , | \
         grep "${JITGC:+^rejected}" | diff $t.jwref - > $t.jwdiff; then
    echo "$t: the counts of the JIT differ from $t.jitref, see $t.jwdiff"; fail=1
  else
    echo "$t: same output as the interpreter, $calls calls of compiled code"
    rm -f $t.jwint $t.jwjit $t.jwout $t.jwdiff $t.jwref
  fi
  rm -f $t-int.js $t-jit.js
done
exit $fail
