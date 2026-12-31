-- JitCompile for the JIT for WebAssembly: its main outside a callback, then inside one (see JitWasmRun).
module JitWasmCompile(main) where
import qualified JitCompile
import JitWasmRun

main :: IO ()
main = twice JitCompile.main
