-- JitResched for the JIT for WebAssembly: its main inside a callback (see JitWasmRun).
module JitWasmResched(main) where
import qualified JitResched
import JitWasmRun

main :: IO ()
main = inEventCallback JitResched.main
