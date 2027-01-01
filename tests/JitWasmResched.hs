-- JitResched for the JIT for WebAssembly: its main inside a callback (see JitWasmRun).
-- Inside a callback the slice is 10^9 reductions (CALLBACK_SLICE), so
-- compiled code reaches no end of a slice here: the test checks the results
-- of JitResched, not preemption of compiled code.
module JitWasmResched(main) where
import qualified JitResched
import JitWasmRun

main :: IO ()
main = inEventCallback JitResched.main
