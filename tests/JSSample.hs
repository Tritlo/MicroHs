-- The hot-node sampler (+RTS -S) samples the work done in callbacks, and a callback
-- does not yield, as without sampling (emscripten target).  The test runs with
-- +RTS -S1000000 -RTS: main does too little to be sampled, so the samples come from
-- the callbacks.
--   long:  one callback of about 47M reductions, called from the event loop.
--   short: 100000 callbacks of about 300 reductions each, called from an import.
--          Each is shorter than an interval, so they are only sampled if the count
--          down goes on from one callback to the next.
module JSSample(main) where
import Control.Concurrent
import Data.IORef
import GHC.Wasm.Prim
import System.Environment

foreign import javascript unsafe "setTimeout(() => $1(), 0)" later :: JSVal -> IO ()
foreign import javascript unsafe "for (var i = 0; i < $2; i++) $1()" callMany :: JSVal -> Int -> IO ()

loop :: Int -> Int -> Int
loop 0 acc = acc
loop n acc = acc `seq` loop (n - 1) ((acc * 7 + n) `rem` 1000003)

main :: IO ()
main = do
  args <- getArgs
  case args of
    ["short"] -> do
      ref <- newIORef 0
      cb <- syncCallback $ modifyIORef' ref (loop 20)
      callMany cb 100000
      freeJSVal cb
      readIORef ref >>= print
    _ -> do
      done <- newEmptyMVar
      cb <- syncCallback $ do
        print (loop 2000000 0)
        putMVar done ()
      later cb
      takeMVar done
      freeJSVal cb
