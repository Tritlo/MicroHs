-- Run a test body where the JIT for WebAssembly runs compiled code: inside a
-- JavaScript callback.  See jitwasm.sh, which compares the output of a test
-- built with the JIT (emscripten_jit) with the same test built without it.
module JitWasmRun(inCallback, twice) where
import Data.IORef
import GHC.Wasm.Prim

foreign import javascript unsafe "$1()" callNow :: JSVal -> IO ()
foreign import javascript unsafe "setTimeout($1, 0)" callLater :: JSVal -> IO ()

-- | Run the action inside a synchronous JavaScript callback.  It must not
-- block (takeMVar, threadDelay, a safe import), as any such callback.
inCallback :: IO () -> IO ()
inCallback act = do
  cb <- syncCallback act
  callNow cb
  freeJSVal cb

-- | Run the action once outside a callback, where its functions get used (and,
-- with +RTS -j, compiled), and then once more inside a callback that the event
-- loop calls, where compiled code runs.  That callback may block: the rest of
-- the action then runs outside the callback, with the original graphs.  A
-- shared value (a CAF) that the first run evaluated is not evaluated again.
twice :: IO () -> IO ()
twice act = do
  act
  self <- newIORef jsUndefined
  cb <- syncCallback (act >> readIORef self >>= freeJSVal)
  writeIORef self cb
  callLater cb
