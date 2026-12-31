-- JitResched for the JIT for WebAssembly: its main outside a callback, then inside one (see JitWasmRun).
module JitWasmResched(main) where
import qualified JitResched
import JitWasmRun

main :: IO ()
main = twice JitResched.main
