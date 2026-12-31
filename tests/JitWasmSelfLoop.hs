-- JitSelfLoop for the JIT for WebAssembly: its main outside a callback, then inside one (see JitWasmRun).
module JitWasmSelfLoop(main) where
import qualified JitSelfLoop
import JitWasmRun

main :: IO ()
main = twice JitSelfLoop.main
