-- JitSeqDiv for the JIT for WebAssembly: its main outside a callback, then inside one (see JitWasmRun).
module JitWasmSeqDiv(main) where
import qualified JitSeqDiv
import JitWasmRun

main :: IO ()
main = twice JitSeqDiv.main
