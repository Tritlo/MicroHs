-- The JIT for WebAssembly (the emscripten_jit target): compiled code runs inside
-- a synchronous JavaScript callback, and the original graph elsewhere.  The
-- output is the same as without the JIT; testjitwasm also checks that compiled
-- code ran.
module JitWasm where
import Control.Exception
import Mhs.Compile
import GHC.Wasm.Prim

foreign import javascript unsafe "$1()" callJS :: JSVal -> IO ()

-- Run the action inside a synchronous JavaScript callback.
inCallback :: IO () -> IO ()
inCallback act = do
  cb <- syncCallback act
  callJS cb
  freeJSVal cb

absdiff :: Int -> Int -> Int
absdiff x y = if x < y then y - x else x - y

nfib :: Int -> Int
nfib n = if n < 2 then 1 else nfib (n - 1) + nfib (n - 2) + 1

safeDiv :: Int -> Int -> Int
safeDiv x y = x `quot` y + 1

sumTo :: Int -> Int -> Int
sumTo acc n = if n == 0 then acc else acc `seq` sumTo (acc + n) (n - 1)

squares :: Int -> [Int]
squares n = [ i * i | i <- [1 .. n] ]

main :: IO ()
main = do
  -- Use the functions first, so that their graphs are evaluated when compiled.
  print (absdiff 1 2, nfib 10, safeDiv 7 2, sumTo 0 10, sum (squares 3))
  let a = compile absdiff
      f = compile nfib
      d = compile safeDiv
      s = compile sumTo
      q = compile squares
  print (a 3 10, f 15, d 9 3, s 0 100, sum (q 10))   -- outside a callback: the original graphs
  inCallback $ do
    print (a 3 10, a 10 3)
    print (f 20)
    print (d 9 3)
    r <- try (evaluate (d 1 0))
    print (either (\ e -> show (e :: ArithException)) show r)
    print (s 0 100000)
    print (sum (q 1000))
  print (f 15)
