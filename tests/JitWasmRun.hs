-- Run a test body where the JIT for WebAssembly runs compiled code: inside a
-- JavaScript callback.  See jitwasm.sh, which compares the output of a test
-- built with the JIT (emscripten_jit) with the same test built without it.
module JitWasmRun(inCallback, inEventCallback) where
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

-- | Run the action inside a callback that the event loop calls, where compiled
-- code runs.  This callback may block (on an MVar, a delay, a thread): the rest
-- of the action then runs outside the callback, with the original graphs.
inEventCallback :: IO () -> IO ()
inEventCallback act = do
  self <- newIORef jsUndefined
  cb <- syncCallback (act >> readIORef self >>= freeJSVal)
  writeIORef self cb
  callLater cb
