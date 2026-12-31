-- JitAuto for the JIT for WebAssembly: its main outside a callback, then inside one (see JitWasmRun).
module JitWasmAuto(main) where
import qualified JitAuto
import JitWasmRun

main :: IO ()
main = twice JitAuto.main
