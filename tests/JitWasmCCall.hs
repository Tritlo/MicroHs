-- JitCCall for the JIT for WebAssembly: its main outside a callback, then inside one (see JitWasmRun).
module JitWasmCCall(main) where
import qualified JitCCall
import JitWasmRun

main :: IO ()
main = twice JitCCall.main
