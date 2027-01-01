-- JitSelfLoop for the JIT for WebAssembly: its main inside a callback (see JitWasmRun).
-- The space probe of JitSelfLoop (a weak pointer that a collection clears)
-- depends on when the collections occur.  So its line is not an oracle across
-- collection schedules: with JITGC=1 (+RTS -jgc), or with another heap size,
-- it can differ from the interpreter's line although the JIT is correct.
module JitWasmSelfLoop(main) where
import qualified JitSelfLoop
import JitWasmRun

main :: IO ()
main = inEventCallback JitSelfLoop.main
