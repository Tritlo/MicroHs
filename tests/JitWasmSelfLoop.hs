-- JitSelfLoop for the JIT for WebAssembly: its main inside a callback (see JitWasmRun).
module JitWasmSelfLoop(main) where
import qualified JitSelfLoop
import JitWasmRun

main :: IO ()
main = inEventCallback JitSelfLoop.main
