-- JitCCall for the JIT for WebAssembly: its main inside a callback (see JitWasmRun).
module JitWasmCCall(main) where
import qualified JitCCall
import JitWasmRun

main :: IO ()
main = inEventCallback JitCCall.main
