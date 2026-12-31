-- JitCompile for the JIT for WebAssembly: its main inside a callback (see JitWasmRun).
module JitWasmCompile(main) where
import qualified JitCompile
import JitWasmRun

main :: IO ()
main = inEventCallback JitCompile.main
