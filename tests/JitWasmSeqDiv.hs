-- JitSeqDiv for the JIT for WebAssembly: its main inside a callback (see JitWasmRun).
module JitWasmSeqDiv(main) where
import qualified JitSeqDiv
import JitWasmRun

main :: IO ()
main = inEventCallback JitSeqDiv.main
