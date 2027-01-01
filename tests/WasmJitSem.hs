-- The semantics of compiled code of the JIT for WebAssembly (emscripten_jit)
-- against the interpreter.  Each function runs first with its original graph,
-- which compile needs evaluated.  Then the function that compile returns runs
-- inside a JavaScript callback, where compiled code runs.  A line gives the
-- results of the original; it has "compiled:" and the other results when the
-- two differ.  testwasmjitsem also checks how many functions compiled.
-- Each function is written so that the operation is in its compiled code, not
-- in a partial application that the interpreter finishes.
module WasmJitSem(main) where
import Control.Exception
import Data.Bits
import Data.ByteString(ByteString, pack)
import Data.Int
import Data.IORef
import Data.Word
import GHC.Wasm.Prim
import Mhs.Compile
import Primitives(primDoubleFromInt, primDoubleFromWord, primDoubleFromInt64, primDoubleToInt,
                  primFloatFromInt, primFloatFromWord, primFloatToInt, primFloatToDouble, primDoubleToFloat,
                  primInt64ToInt, primWord64ToWord, primWordToWord64, primWordToFloatRaw, primWordFromFloatRaw,
                  primDoubleTrunc, primDoubleFloor, primDoubleCeil, primDoubleRint,
                  primFloatTrunc, primFloatFloor, primFloatCeil, primFloatRint, primRnfNoErr,
                  IOArray, primArrAlloc, primArrRead, primArrWrite,
                  primIntSubR, primWordSubR, primInt64SubR, primWord64SubR)
import System.IO.Unsafe(unsafePerformIO)
import System.Mem(performGCWithReduction)
import System.RTS(Stats(..), getStats)

foreign import javascript unsafe "$1()" callJS :: JSVal -> IO ()
foreign import ccall unsafe "math.h sqrt" c_sqrt :: Double -> Double
foreign import ccall unsafe "math.h atan2" c_atan2 :: Double -> Double -> Double
foreign import ccall unsafe "math.h sinf" c_sinf :: Float -> Float
foreign import ccall unsafe "stdlib.h labs" c_labs :: Int -> Int
foreign import ccall unsafe "stdlib.h llabs" c_llabs :: Int64 -> Int64

primBSReadKind :: Int -> ByteString -> Int -> IO a
primBSReadKind = _primitive "BS.read"

inCallback :: IO () -> IO ()
inCallback act = do
  cb <- syncCallback act
  callJS cb
  freeJSVal cb

tryShow :: Show a => a -> IO String
tryShow x = do
  r <- try (evaluate (let s = show x in length s `seq` s))
  return $ either (\ e -> "<" ++ tidy (show (e :: SomeException)) ++ ">") id r
  where
    -- An error call without its place in this file, so that the reference
    -- does not change when the file does.
    tidy s | take 7 s == "error: " = "error: " ++ afterPlace (dropWhile (/= ',') s)
           | otherwise = s
    afterPlace (':' : ' ' : m) = m
    afterPlace (_ : t) = afterPlace t
    afterPlace [] = []

-- As check2, with arguments that are thunks, not values.
check2Lazy :: Show c => String -> (Double -> Double -> c) -> [(Double, Double)] -> IO (IO ())
check2Lazy name f xys = do
  let run h = mapM (\ (x, y) -> tryShow (h (x + 0.5) (y + 0.5))) xys
  rs <- run f
  let g = compile f
  return $ do
    cs <- run g
    putStrLn $ name ++ ": " ++ unwords rs ++ (if cs == rs then "" else "  compiled: " ++ unwords cs)

-- Run f on the inputs with its original graph; give the action that runs the
-- compiled f on them inside the callback and prints the line.
check :: Show b => String -> (a -> b) -> [a] -> IO (IO ())
check name f xs = do
  rs <- mapM (tryShow . f) xs
  let g = compile f
  return $ do
    cs <- mapM (tryShow . g) xs
    putStrLn $ name ++ ": " ++ unwords rs ++ (if cs == rs then "" else "  compiled: " ++ unwords cs)

check2 :: Show c => String -> (a -> b -> c) -> [(a, b)] -> IO (IO ())
check2 name f xys = do
  rs <- mapM (\ (x, y) -> tryShow (f x y)) xys
  let g = compile f
  return $ do
    cs <- mapM (\ (x, y) -> tryShow (g x y)) xys
    putStrLn $ name ++ ": " ++ unwords rs ++ (if cs == rs then "" else "  compiled: " ++ unwords cs)

-- Casts between an Int and an Int64 (JU_CAST, JI_MOVW).  A 32-bit Int stays
-- sign extended, so the cast must keep the low 32 bits before the division.
castItoi :: Int64 -> Int
castItoi x = primInt64ToInt x `quot` 2
castUtou :: Word64 -> Word
castUtou x = primWord64ToWord x `quot` 2
castUtoU :: Word -> Word64
castUtoU w = primWordToWord64 w `quot` 2

-- Int arithmetic wraps at 32 bits (JI_ADD, JI_SUB, JI_MUL, JI_NEG, JI_NOT).
iarith :: Int -> Int -> Int
iarith x y = (x + y) * 3 - x
ineg :: Int -> Int
ineg x = 1 + negate x
inot :: Int -> Int
inot x = 1 + complement x
ibits :: Int -> Int -> Int
ibits x y = (x .&. y) + 2 * (x .|. y) + 3 * xor x y
i64arith :: Int64 -> Int64 -> Int64
i64arith x y = (x + y) * 3 - (x .&. y)

-- subtract x y is y - x (T_SUBR, T_USUBR, T_SUBR64, T_USUBR64).  In subLoop
-- the argument of the self loop is a value, not a thunk.
subR :: Int -> Int -> Int
subR x y = 1 + primIntSubR x y
subRW :: Word -> Word -> Word
subRW x y = 1 + primWordSubR x y
subR64 :: Int64 -> Int64 -> Int64
subR64 x y = 1 + primInt64SubR x y
subRW64 :: Word64 -> Word64 -> Word64
subRW64 x y = 1 + primWord64SubR x y
subLoop :: Int -> Int -> Int
subLoop n acc = if n == 0 then acc else subLoop (primIntSubR 1 n) (acc + n)

-- Division: the guards come first, and a remainder by -1 does not trap
-- (JI_SDIV, JI_SREM, JI_UDIV, JI_UREM).
iquot :: Int -> Int -> Int
iquot x y = 1 + quot x y
irem :: Int -> Int -> Int
irem x y = 1 + rem x y
wquot :: Word -> Word -> Word
wquot x y = 1 + quot x y
wrem :: Word -> Word -> Word
wrem x y = 1 + rem x y
wlt :: Word -> Word -> Int
wlt x y = if x < y then 1 else 0

-- Shifts by a register count take it modulo 32, as the evaluator does
-- (JI_SHL, JI_SAR, JI_SHR); unsafeShift is undefined from 32 on.
shlI :: Int -> Int -> Int
shlI x n = 1 + unsafeShiftL x n
sarI :: Int -> Int -> Int
sarI x n = 1 + unsafeShiftR x n
shrW :: Word -> Int -> Word
shrW x n = 1 + unsafeShiftR x n
-- Shifts by a constant (JI_SHLI, JI_SARI, JI_SHRI), also of 32 and more.
shlC :: Int -> Int
shlC x = 1 + unsafeShiftL x 3 + unsafeShiftL x 33
sarC :: Int -> Int
sarC x = 1 + unsafeShiftR x 3 + unsafeShiftR x 35
shrC :: Word -> Word
shrC x = 1 + unsafeShiftR x 3 + unsafeShiftR x 34

-- Bit counts (JI_POPCNT, JI_CLZ, JI_CTZ), of an Int and of an Int64.
bitsI :: Int -> Int
bitsI x = popCount x + 100 * countLeadingZeros x + 10000 * countTrailingZeros x
bitsI64 :: Int64 -> Int
bitsI64 x = popCount x + 100 * countLeadingZeros x + 10000 * countTrailingZeros x

-- Conversions (JI_SCVTF, JI_UCVTF, JI_FCVTZS, JI_FCVT, and the slow path of
-- TO_INT for a value of 2^63 or more, an infinity, and NaN).
i2d :: Int -> Double
i2d x = 1 + primDoubleFromInt x
w2d :: Word -> Double
w2d x = 1 + primDoubleFromWord x
i642d :: Int64 -> Double
i642d x = 1 + primDoubleFromInt64 x
i2f :: Int -> Float
i2f x = 1 + primFloatFromInt x
w2f :: Word -> Float
w2f x = 1 + primFloatFromWord x
d2i :: Double -> Int
d2i x = 1 + primDoubleToInt x
f2i :: Float -> Int
f2i x = 1 + primFloatToInt x
f2d :: Float -> Double
f2d x = 1 + primFloatToDouble x
d2f :: Double -> Float
d2f x = 1 + primDoubleToFloat x

-- Rounding (JI_FRINTZ, JI_FRINTM, JI_FRINTP, JI_FRINTN): the sum of the four
-- roundings, as 1000s, 100s, 10s, and 1s.
roundD :: Double -> Double
roundD x = 1000 * primDoubleTrunc x + 100 * primDoubleFloor x + 10 * primDoubleCeil x + primDoubleRint x
roundF :: Float -> Float
roundF x = 1000 * primFloatTrunc x + 100 * primFloatFloor x + 10 * primFloatCeil x + primFloatRint x

-- The bits of a Float (JU_CAST of toFlt, JI_MOVW of fromFlt).
fromFlt :: Float -> Word
fromFlt x = 1 + primWordFromFloatRaw x
toFlt :: Word -> Float
toFlt w = 1 + primWordToFloatRaw w

-- Floating point compares with NaN (JI_FCMP), each in compiled code.
dcmp :: Int -> Double -> Double -> Int
dcmp k x y = case k of
  0 -> if x < y then 1 else 0
  1 -> if x <= y then 1 else 0
  2 -> if x > y then 1 else 0
  3 -> if x >= y then 1 else 0
  4 -> if x == y then 1 else 0
  _ -> if x /= y then 1 else 0
fcmp :: Float -> Float -> Int
fcmp x y = (if x < y then 1 else 0) + (if x == y then 2 else 0)

-- A comparison in tail position returns its Bool (Note [A comparison in
-- tail position] in jit.c): signed, unsigned, Double with NaN, Float, a
-- literal on the left, an operand that is a call of another compiled
-- function, an operand that raises, and the second arm of &&.  Each does
-- arithmetic on an operand, so that it is not the primitive itself, which
-- compile declines.
tltI :: Int -> Int -> Bool
tltI x y = x < y * 2
tleW :: Word -> Word -> Bool
tleW x y = x <= y + 1
tgeD :: Double -> Double -> Bool
tgeD x y = x >= y * 0.5
tneD :: Double -> Double -> Bool
tneD x y = x /= y + 1
tgtF :: Float -> Float -> Bool
tgtF x y = x > y * 2
tlitI :: Int -> Bool
tlitI x = 5 < x * 3
tcallI :: Int -> Bool
tcallI x = letStep x 2 == 2 * x
tdivI :: Int -> Int -> Bool
tdivI x y = quot x y > 0
tandD :: Double -> Double -> Bool
tandD x y = x < 1 && y >= 2
-- Float against Double.
fadd :: Float -> Float -> Float
fadd x y = 1 + (x + y)

-- Reads of a ByteString (JI_LOADM), of each width, signed and unsigned.
bsBytes :: ByteString
bsBytes = pack [0x81, 0xff, 0x7f, 0x80, 1, 2, 3, 4, 0, 0, 0, 0, 0, 0, 0xf8, 0x3f]
rdW8, rdI8, rdI16, rdI32, rdInt :: Int -> Int
rdW8 i = 1 + fromIntegral (unsafePerformIO (primBSReadKind 0 bsBytes i) :: Word8)
rdI8 i = 1 + fromIntegral (unsafePerformIO (primBSReadKind 3 bsBytes i) :: Int8)
rdI16 i = 1 + fromIntegral (unsafePerformIO (primBSReadKind 4 bsBytes i) :: Int16)
rdI32 i = 1 + fromIntegral (unsafePerformIO (primBSReadKind 5 bsBytes i) :: Int32)
rdInt i = 1 + (unsafePerformIO (primBSReadKind 6 bsBytes i) :: Int)
rdDbl :: Int -> Double
rdDbl i = 1 + (unsafePerformIO (primBSReadKind 9 bsBytes i) :: Double)

-- The default arm of a case pops the fields of the constructor (JI_ADDSTKW).
-- With few constructors, the compiler gives every one its own arm.
data U = U1 Int | U2 Int Int | U3 Int Int Int | U4 Int | U5 Int Int | U6 | U7 Int | U8 Int Int | U9 Int Int Int | U10
mkU :: Int -> U
mkU k = case k of { 0 -> U1 5; 1 -> U2 1 2; 2 -> U3 1 2 3; 3 -> U4 4; 4 -> U5 1 2; 5 -> U6; 6 -> U7 1; 7 -> U8 1 2;
                    8 -> U9 1 2 3; _ -> U10 }
caseDef :: Int -> Int
caseDef k = 1 + (case mkU k of { U1 x -> x; U3 a b c -> a + b + c; _ -> 7 })

-- A lifted helper calls the function through its stub (JB_FORWARD, JI_BR).
stubby :: Int -> Int
stubby n = if n <= 0 then 1 else helper (n - 1) + helper (n - 2)
  where helper k = stubby k * 2 + k

-- rnf without errors meets a C call in compiled code (JI_CHECK_RNF taken,
-- JB_RNF_ABORT): the rnf stops, and the value stays unevaluated.
rnfC :: Double -> Double
rnfC x = c_sqrt x + 1
checkRnf :: IO (IO ())
checkRnf = do
  let run f = do
        let v = f 4
        primRnfNoErr v `seq` return ()
        tryShow v
  r <- run rnfC
  let g = compile rnfC
  return $ do
    c <- run g
    putStrLn $ "rnfAbort: " ++ r ++ (if c == r then "" else "  compiled: " ++ c)

-- Direct C calls (JI_CCALL_CALL): f64.sqrt, and imports of the types d, f, I, and L.
ccall :: Double -> Double -> Double
ccall x y = c_sqrt (x * x + y * y) + c_atan2 y x
ccallF :: Float -> Float
ccallF x = c_sinf x + 1
ccallI :: Int -> Int
ccallI x = c_labs x + 1
ccallL :: Int64 -> Int64
ccallL x = c_llabs x + 1

-- Speculative values (Note [Speculative values] in jit.c): a lazy let, and an
-- argument of a call, of total arithmetic or a compare on parameters.  With
-- values the code computes it at once; with thunks it builds the graph.
specLet :: Double -> Double -> Double
specLet x y =
  let s = x + y * 2
      c = x > y
  in  if y > 100 then 0 else if c then s else s + 1
specArg :: Double -> Double -> Double
specArg x y = doubling (x * y + 1) (2 :: Int)
specLetArg :: Double -> Double -> Double
specLetArg x y = let t = doubling (x - y) (1 :: Int) in if x > 2 then t + 1 else 0
doubling :: Double -> Int -> Double
doubling d n = if n == 0 then d else doubling (d * 2) (n - 1)

-- Laziness of speculative values: an operand that is bottom and not demanded,
-- a value forced on one path only, a division by zero not demanded, and a
-- chain of lets.  Compiled code must raise exactly where the interpreter does.
specDiscard :: Double -> Double -> Double
specDiscard x y =
  let s = x + y * 2
      c = x > y
  in  if y > 100 then 0 else if c then s else s + 1
specOnePath :: Double -> Double -> Double
specOnePath x y =
  let s = x * y
  in  if y > 0 then (x `seq` s) else 7
specDiv :: Int -> Int -> Int
specDiv x y =
  let q = x `quot` y
      r = x `rem` y
  in  if y == 0 then 1 else q + r
specNest :: Double -> Double -> Double
specNest x y =
  let a = x + 1
      b = a * y
      c = b > x
  in  if y > 100 then 0 else if c then b else a

-- A loop of self tail calls (Note [Self loops on WebAssembly] in jit.c).
sumLoop :: Int -> Int -> Int
sumLoop acc n = if n == 0 then acc else acc `seq` sumLoop (acc + n) (n - 1)

-- The loop allocates no spine after its first iteration: the compiled sumLoop
-- allocates 2 cells in each iteration, the values of its two arguments.  Only
-- the compiled loop is measured, so the line starts with a space, which keeps
-- it out of the comparison with WasmJitSem.ref; testwasmjitsem finds it in the
-- output.  (Under +RTS -jgc the count is larger: an allocation slow path
-- counts the rest of the run of free cells that the stress leaves unused.)
checkLoopCells :: IO (IO ())
checkLoopCells = do
  let g = compile sumLoop
  _ <- return $! sumLoop 0 10
  return $ do
    s0 <- getStats
    _ <- return $! g 0 100000
    s1 <- getStats
    let per = (fromIntegral (cellsAllocated s1 - cellsAllocated s0) :: Double) / 100000
    putStrLn $ " sumLoop cells per iteration: " ++ show (round per :: Int)

-- A self loop that allocates in each iteration, a cons and a Double.  Under
-- +RTS -jgc each allocation collects, so the spine that the loop changes in
-- place is a root at each collection, and its cells keep the arguments.
loopAlloc :: Int -> Double -> [Double] -> Double
loopAlloc n acc xs = acc `seq` if n == 0 then acc + sum xs else loopAlloc (n - 1) (acc + 0.5) (acc : xs)

-- An exception in the middle of a self loop, caught, and the same thunk
-- evaluated again: the second evaluation must raise the same exception, as a
-- redex that is the application of the loop to its last arguments does, not
-- find a blackhole (<<loop>>).  loopDiv raises in its own code (a division by
-- 0); loopErr raises in the evaluator, which evaluates a thunk that the loop
-- forces.  Then a new call runs to its end.
loopDiv :: Int -> Int -> Int
loopDiv n acc = acc `seq` if n == 0 then acc else let d = quot 100 (n - 7) in d `seq` loopDiv (n - 1) (acc + d)
loopErr :: Int -> Int -> Int
loopErr n acc = acc `seq` if n == 0 then acc else let y = if n == 7 then error "seven" else n in y `seq` loopErr (n - 1) (acc + y)
checkLoopThrow :: String -> (Int -> Int -> Int) -> IO (IO ())
checkLoopThrow name f = do
  let run h = do
        let t = h 20 0
        a <- tryShow t
        b <- tryShow t
        c <- tryShow (h 5 0)
        return (unwords [a, b, c])
  r <- run f
  let g = compile f
  return $ do
    c <- run g
    putStrLn $ name ++ ": " ++ r ++ (if c == r then "" else "  compiled: " ++ c)

-- A self loop that leaves through the evaluator every 10th iteration: the
-- tail call of the function k is not a call of the loop, so the redex goes
-- back to the evaluator, and k enters the loop again with a new spine.  Its
-- accumulator is a thunk in the iterations before each exit.
loopHop :: (Int -> Int -> Int) -> Int -> Int -> Int
loopHop k n acc =
  if n == 0 then acc
  else if rem n 10 == 0 then acc `seq` k (n - 1) (acc + n)
  else loopHop k (n - 1) (acc + n)
checkLoopHop :: IO (IO ())
checkLoopHop = do
  let run h = let k n a = h k n a in mapM (tryShow . k 95) [0, 1000]
  r <- run loopHop
  let g = compile loopHop
  return $ do
    c <- run g
    putStrLn $ "loopHop: " ++ unwords r ++ (if c == r then "" else "  compiled: " ++ unwords c)

-- Tail calls between two compiled functions (Note [Tail calls of compiled
-- code] in jit_wasm.c): ping calls pong with a return_call of its f, and
-- under +RTS -jgc the collection before each call comes first.
ping :: Int -> Int -> Int
ping n acc = if n == 0 then acc else acc `seq` pong (n - 1) (acc + 1)
pong :: Int -> Int -> Int
pong n acc = if n == 0 then acc else acc `seq` ping (n - 1) (acc + 2)

-- A direct call of compiled code (Note [Direct calls of compiled code] in
-- jit_wasm.c), deeper than the depth guard, where the helper takes over.
sumRec :: Int -> Int
sumRec n = if n == 0 then 0 else n + sumRec (n - 1)

-- Mutual recursion: the function calls a lifted helper directly, and the
-- helper calls the function through its forwarding stub and the helper of the
-- runtime, because the function is compiled after the helper.
evenSum :: Int -> Int
evenSum n = if n <= 0 then 0 else n + oddSum (n - 1) * 2
oddSum :: Int -> Int
oddSum n = if n <= 0 then 1 else n * 3 + evenSum (n - 2) + evenSum (n - 1)

-- Exceptions thrown through direct calls, and caught, more often than the
-- depth guard allows; compiled code must run after them (the count of original
-- graphs in the target does not grow).
throwAt :: Int -> Int
throwAt n = if n == 0 then error "boom" else 1 + throwAt (n - 1)
checkThrows :: IO (IO ())
checkThrows = do
  let run f = do
        rs <- mapM (\ k -> tryShow (f (k `rem` 7))) [1 .. 1500 :: Int]
        return (show (length (filter (== "<error: boom>") rs)) ++ " caught")
  r <- run throwAt
  let g = compile throwAt
  return $ do
    c <- run g
    putStrLn $ "throwAt: " ++ r ++ (if c == r then "" else "  compiled: " ++ c)

-- A compilation where one function is declined, the local loop with an array
-- write, which stays its graph, and the other runs compiled (Note [Declines
-- per function] in jit.c).
declOne :: IOArray Int -> Int -> Int
declOne a n = unsafePerformIO (fill n >> primArrRead a n) + n
  where fill k = if k < 0 then return () else primArrWrite a k (k * k) >> fill (k - 1)
-- Direct calls of the function itself (Note [Direct calls of compiled code]
-- in jit_wasm.c).  deepRec crosses the depth guard: 1,000 levels run
-- compiled, the level after them runs its original graph through the helper,
-- and the value comes back through all of them.  testwasmjitsem counts its
-- original graph.
deepRec :: Int -> Int
deepRec n = if n == 0 then 7 else n `rem` 5 + deepRec (n - 1)

-- deepThrow raises at the bottom of 900 direct calls of itself; the handler
-- outside catches it.  A second run, and then deepRec 999, which runs with
-- no original graph, show that the stack pointer and jit_depth are right
-- after the unwind (a depth left too high would reach the guard early, and
-- testwasmjitsem would count more original graphs).
deepThrow :: Int -> Int
deepThrow n = if n == 0 then error "bottom" else n `rem` 3 + deepThrow (n - 1)
checkDeepThrow :: IO (IO ())
checkDeepThrow = do
  let run f g = do
        a <- tryShow (f 900)
        b <- tryShow (f 900)
        c <- tryShow (g 999)
        return (unwords [a, b, c])
  r <- run deepThrow deepRec
  let f = compile deepThrow
      g = compile deepRec
  return $ do
    c <- run f g
    putStrLn $ "deepThrow: " ++ r ++ (if c == r then "" else "  compiled: " ++ c)

-- The argument of a direct call of itself is a thunk that the callee
-- evaluates with the helper, and the evaluation allocates; under +RTS -jgc
-- it collects in the middle of the direct calls.
argRec :: Int -> Int
argRec n = if n <= 0 then 0 else 1 + argRec (predAlloc n)
predAlloc :: Int -> Int
predAlloc n = length (replicate (n - 1) ())

-- The force of a lazy let of a call of another compiled function with all
-- its arguments is a direct call of it (Note [Direct calls at the force of a
-- lazy let] in jit.c).  letStep is a self loop, compiled before the functions
-- that call it.  Each let is lazy: the first branch does not use it.  And
-- each let has two uses, so that the front end keeps it.  In letForce the
-- list between the let and the force allocates in compiled code, so under
-- +RTS -jgc collections come between them.
letStep :: Int -> Int -> Int
letStep a b = if b <= 0 then a else letStep (a + 3) (b - 1)
letForce :: Int -> Int
letForce n =
  let t = letStep n 5
  in  if n > 1000 then 0 else length [n, n + 1, n + 2] + t * t

-- The force with seq of a let whose value is a constructor with three
-- fields: the callee leaves its spine, and the helper continues from the node
-- of the let.
letTri :: Int -> Int -> (Int, Int, Int)
letTri a b = if b <= 0 then (a, a + 1, a + 2) else letTri (a + 2) (b - 1)
letSeq :: Int -> Int
letSeq n =
  let t = letTri n 4
  in  if n > 1000 then 0 else t `seq` case t of (x, y, z) -> x + y * z

-- k forces the thunk of the let first, and the force in letFirst then finds
-- a value, or an indirection to one.  k runs in the evaluator (kI), or it is
-- compiled (kC).
letFirst :: (Int -> Int) -> Int -> Int
letFirst k n =
  let t = letStep n 5
  in  if n > 1000 then 0 else k t + t
letOne :: Int -> Int
letOne x = x `seq` 1
checkLetFirst :: IO (IO ())
checkLetFirst = do
  let kI x = x `seq` 2
      run h k = mapM (tryShow . h k) [3, 2000]
  r <- run letFirst kI
  s <- run letFirst letOne
  let g = compile letFirst
      kC = compile letOne
  return $ do
    a <- run g kI
    b <- run g kC
    putStrLn $ "letFirst: " ++ unwords (r ++ s) ++ (if a ++ b == r ++ s then "" else "  compiled: " ++ unwords (a ++ b))

-- The callee raises for 7.  k keeps the thunk of the let before the force,
-- and after the handler a second evaluation of the same thunk raises again.
-- For 8 the thunk has a value.
letBoom :: Int -> Int -> Int
letBoom a b = if a == 7 then error "seven" else if b <= 0 then a else letBoom a (b - 1)
letRaise :: (Int -> ()) -> Int -> Int
letRaise k n =
  let t = letBoom n 3
  in  if n > 1000 then 0 else k t `seq` 1 + t
checkLetRaise :: IO (IO ())
checkLetRaise = do
  ref <- newIORef 0
  let keep x = unsafePerformIO (writeIORef ref x)
      run h = fmap concat $ mapM (\ n -> do
                a <- tryShow (h keep n)
                t <- readIORef ref
                b <- tryShow t
                return [a, b]) [7, 8]
  r <- run letRaise
  let g = compile letRaise
  return $ do
    c <- run g
    putStrLn $ "letRaise: " ++ unwords r ++ (if c == r then "" else "  compiled: " ++ unwords c)

-- The look-through: the thunk of each let applies p, a let of a partial
-- application of letStep, which the two lets share.  The front end lifts
-- t1 * t1 and t2 * t2 into functions of their own, which get p as a
-- parameter, so the look-through goes across the lift.  letStep is a self
-- loop: if it changed the cells of p, which are not its own, t2 would be
-- wrong.
letPap :: Int -> Int
letPap n =
  let p = letStep n
      t1 = p 5
      t2 = p 7
  in  if n > 1000 then 0 else t1 * t1 + t2 * t2

-- A worker whose own parameter f is a partial application of letStep in the
-- first iterations and another function after them.  Only a free variable of
-- a lifted function, which each call passes unchanged, can have a hint, so f
-- has none, and the helper evaluates each force of t.
letSwap :: Int -> Int
letSwap n = go (letStep n) 6 0
  where
    go f i acc =
      let t = f i
      in  if i <= 0 then acc else acc `seq` go (if i == 3 then letOther else f) (i - 1) (acc + t * t)
letOther :: Int -> Int
letOther i = if i <= 0 then 1 else letOther (i - 1) + 2

-- The partial application is of laterA, which the compilation of laterA
-- compiles after laterB (as evenSum and oddSum): in laterB it is still a
-- forwarding stub.  So the functions that the front end lifts out of laterB
-- get no hint, and the helper evaluates each force.
laterA :: Int -> Int -> Int
laterA k n = if n <= 0 then k else laterB k n + 1
laterB :: Int -> Int -> Int
laterB k n =
  let p = laterA (k + 1)
      t1 = p (n - 1)
      t2 = p (n - 2)
  in  if n > 1000 then 0 else (t1 * t1 + t2 * t2) `rem` 1000

-- A case on the result of a known compiled function is a direct call
-- (JB_EVAL with JI_CALL_JIT, Note [Direct calls of compiled code] in
-- jit_wasm.c).  The callee returns a Bool, a constructor without fields of
-- a type with three constructors, a constructor with fields (the helper
-- continues after the call), or it raises.
isBigR :: Int -> Int -> Bool
isBigR n k = if k <= 0 then n > 10 else isBigR (n + 1) (k - 1)
caseBool :: Int -> Int
caseBool n = case isBigR n 3 of { True -> 1; False -> 2 }
data Tri = TA | TB | TC
triOf :: Int -> Int -> Tri
triOf n k = if k <= 0 then (if n < 0 then TA else if n == 0 then TB else TC) else triOf n (k - 1)
caseTri :: Int -> Int
caseTri n = case triOf n 2 of { TA -> 10; TB -> 20; TC -> 30 }
findPos :: Int -> Int -> Maybe Int
findPos n k = if k <= 0 then (if n > 0 then Just n else Nothing) else findPos (n - 1) (k - 1)
caseJust :: Int -> Int
caseJust n = case findPos n 2 of { Just y -> y * 2; Nothing -> -1 }
isBigE :: Int -> Int -> Bool
isBigE n k = if k <= 0 then (if n == 7 then error "seven" else n > 10) else isBigE (n + 1) (k - 1)
caseErr :: Int -> Int
caseErr n = case isBigE n 2 of { True -> 1; False -> 2 }

-- Strict arguments of a self loop (Note [Strict arguments of a self loop] in
-- jit.c): a tail call of the function itself evaluates the arguments of the
-- parameters that the function forces at entry, in the order of the seq
-- chain, before the jump.
walkS :: Int -> [Int] -> Int
walkS a xs = case xs of { [] -> a + 1; _ : ys -> walkS a ys }
-- The strict argument is a direct call of a function that has its own self
-- loop: it walks a shared list of 100 cells.  No row reaches the end of a
-- slice in compiled code: compiled code runs only in a JavaScript callback,
-- where the slice is CALLBACK_SLICE (1,000,000,000 reductions, jsffi.h).
walkCells :: [Int]
walkCells = [1 .. 100]
walkLoop :: [Int] -> Int -> Int -> Int
walkLoop xs acc n = acc `seq` (if n == 0 then acc else walkLoop xs (walkS acc xs) (n - 1))
-- The loop runs at the depth guard (1,000 nested calls of compiled code), so
-- the direct call of its strict argument goes to the helper, which runs the
-- original graph of walkS.  All three arguments come from the caller, so that
-- the call of the loop is not a constant that the first run evaluates.
deepStrict :: Int -> Int -> Int -> Int
deepStrict k a n = if k == 0 then walkLoop walkCells a n else 1 + deepStrict (k - 1) a n
-- Two strict parameters whose new arguments call a function that allocates,
-- and a lazy third parameter, a new list cell that is used at the end.  Under
-- +RTS -jgc each allocation collects.
allocA :: Int -> Int -> Int
allocA a k = if k <= 0 then a else allocA (a + length [k, a]) (k - 1)
rootLoop :: Int -> Int -> [Int] -> Int -> Int
rootLoop a b xs n = a `seq` b `seq` (if n == 0 then a + b + sum xs else rootLoop (allocA a 2) (allocA b 3) (n : xs) (n - 1))
-- Two strict arguments that raise in the same iteration: the first in the
-- order of the seq chain raises, as in the interpreter, in both orders.
twoErr :: Int -> Int -> Int -> Int
twoErr a b n = a `seq` b `seq` (if n == 0 then a + b else twoErr (if n == 3 then error "A" else a + n) (if n == 3 then error "B" else b + n) (n - 1))
twoErrR :: Int -> Int -> Int -> Int
twoErrR a b n = b `seq` a `seq` (if n == 0 then a + b else twoErrR (if n == 3 then error "A" else a + n) (if n == 3 then error "B" else b + n) (n - 1))
-- A strict argument that raises, with the thunk of the call evaluated twice
-- (checkLoopThrow).
strictRaise :: Int -> Int -> Int
strictRaise n acc = acc `seq` (if n == 0 then acc else strictRaise (n - 1) (if n == 7 then error "seven" else acc + n))
-- The body matches before it forces acc, so acc is not forced at entry and
-- its argument stays a thunk: the last one raises, but nothing forces it.
matchFirst :: Int -> Int -> Int
matchFirst n acc = case n of { 0 -> 0; _ -> acc `seq` matchFirst (n - 1) (if n == 1 then error "never" else acc + n) }
-- The strict argument applies an unknown function, a parameter: the helper.
unkLoop :: (Int -> Int) -> Int -> Int -> Int
unkLoop f acc n = acc `seq` (if n == 0 then acc else unkLoop f (f acc) (n - 1))
-- The direct call of the strict argument returns a constructor with fields,
-- which the test after the call does not take as a value: the helper
-- continues from the root.
stepJ :: Maybe Int -> Int -> Maybe Int
stepJ m k = if k <= 0 then (case m of { Nothing -> Just 0; Just x -> Just (x + 1) }) else stepJ m (k - 1)
conLoop :: Maybe Int -> Int -> Maybe Int
conLoop m n = m `seq` (if n == 0 then m else conLoop (stepJ m 1) (n - 1))
-- The shape of a sum over a list: a Double accumulator, and a known compiled
-- function in its new argument.
data Item = IA Double | IB Double Double
addItem :: Double -> Item -> Double
addItem a it = case it of { IA t -> a + t; IB t u -> a + t * u }
sumItems :: Double -> [Item] -> Double
sumItems acc xs = acc `seq` (case xs of { [] -> acc; x : r -> sumItems (addItem acc x) r })

-- A compiled function that returns a constructor with fields leaves its
-- spine on the stack, and the helper returns the constructor without evali
-- when the spine holds all its fields (jit_wasm_eval in eval.c).  The
-- constructors: one field (Just), three fields (K3), two fields with the
-- constructor number 2 (Tg2), the compact pair, which compiled code returns
-- compacted, and K3 applied to one argument, which the application gets its
-- other two arguments from (conPart n 2 7 8), or does not (seqCons).  The
-- sites: the scrutinee of a case (a direct call, after which the helper
-- continues from the root), a case on a thunk (the slow path of
-- JB_EVAL_CONSTR), and seq.  Each consumer evaluates each thunk twice: the
-- second time the node is the constructor already.
data K3 = K3 Int Int Int
data Tg = Tg0 | Tg1 Int | Tg2 Int Int
conOne :: Int -> Int -> Maybe Int
conOne n k = if k <= 0 then Just (n + 1) else conOne n (k - 1)
conThree :: Int -> Int -> K3
conThree n k = if k <= 0 then K3 n (n + 1) (n + 2) else conThree n (k - 1)
conIdx2 :: Int -> Int -> Tg
conIdx2 n k = if k <= 0 then Tg2 n (n * 3) else conIdx2 n (k - 1)
conPair :: Int -> Int -> (Int, Int)
conPair n k = if k <= 0 then (n, n * 5) else conPair n (k - 1)
conPart :: Int -> Int -> (Int -> Int -> K3)
conPart n k = if k <= 0 then K3 n else conPart n (k - 1)
caseCons :: Int -> Int
caseCons n =
  (case conOne n 2 of { Just a -> a; Nothing -> 0 })
  + (case conThree n 2 of K3 a b c -> a * b + c)
  + (case conIdx2 n 2 of { Tg2 a b -> a - b; Tg1 a -> a; Tg0 -> 0 })
  + (case conPair n 2 of (a, b) -> a + b)
  + (case conPart n 2 7 8 of K3 a b c -> a + b * c)
useCons :: Maybe Int -> K3 -> Tg -> (Int, Int) -> K3 -> Int -> Int
useCons m t g p q k =
  if k <= 0 then 0
  else (case m of { Just a -> a; Nothing -> 0 }) + (case t of K3 a b c -> a * b + c)
       + (case g of { Tg2 a b -> a - b; Tg1 a -> a; Tg0 -> 0 }) + (case p of (a, b) -> a + b)
       + (case q of K3 a b c -> a + b * c) + useCons m t g p q (k - 1)
evalCons :: Int -> Int
evalCons n = useCons (conOne n 2) (conThree n 2) (conIdx2 n 2) (conPair n 2) (conPart n 2 7 8) 2
seqAll :: Maybe Int -> K3 -> Tg -> (Int, Int) -> (Int -> Int -> K3) -> Int -> Int
seqAll m t g p f k =
  if k <= 0 then (case f 1 2 of K3 a b c -> a + b + c)
  else m `seq` t `seq` g `seq` p `seq` f `seq` seqAll m t g p f (k - 1)
seqCons :: Int -> Int
seqCons n = seqAll (conOne n 2) (conThree n 2) (conIdx2 n 2) (conPair n 2) (conPart n 2) 2

-- The parameter u is outside the chain, next to the strict parameter acc,
-- and gets an argument that raises if it is forced; the loops never force it
-- (n < 0 does not occur).  u is just before acc, just after it, and just
-- before it in a local loop with a free variable k, which lifting makes the
-- first parameter.  A strict position one off in either direction forces the
-- argument of u and raises.  MicroHs drops a parameter that the body does not
-- use, and it keeps a call of the loop with a constant first argument as a
-- partial application, so u is used in a branch and the first parameter
-- changes.
unusedBefore :: Int -> Int -> Int -> Int
unusedBefore n u acc = acc `seq` (if n == 0 then acc else if n < 0 then u else unusedBefore (n - 1) (error "unused") (acc + n))
unusedAfter :: Int -> Int -> Int -> Int
unusedAfter n acc u = acc `seq` (if n == 0 then acc else if n < 0 then u else unusedAfter (n - 1) (acc + n) (error "unused"))
unusedLocal :: Int -> Int -> Int
unusedLocal k n0 = go n0 n0 0
  where go n u acc = acc `seq` (if n == 0 then acc + k else if n < 0 then u else go (n - 1) (error "unused") (acc + n * k))

-- Strict constructor wrappers at a lazy let (Note [Strict constructor
-- wrappers at a lazy let] in jit.c): the record with five strict fields of
-- JitCompile, whose cells for each element the make target pins (a thunk in
-- place of the constructor takes more cells when it is forced), a 3-field
-- and a 4-field strict constructor, the smallest wrappers that reach the
-- table, and a 1-field and a 2-field one, whose wrappers the extraction
-- copies into their uses (a wrapper of at most JC_INLINE application nodes),
-- so that the let holds a chain of seq on values.  Each compiled function builds each type at a second
-- site too, so that its wrapper is a definition of the request, and each let
-- variable is used in two arguments of the tail call, so that the let stays
-- in the body of the loop with arguments that the loop has evaluated.
data R5 = R5 !Int !Int !Int !Int !Int | R5n
data R3 = R3 !Int !Int !Int | R3n
data R4 = R4 !Int !Int !Int !Int | R4n
data R1 = R1 !Int | R1n
data R2 = R2 !Int !Int | R2n
r5Sum :: [R5] -> Int
r5Sum xs = sum [case p of { R5 a b c d e -> a + b + c + d + e; R5n -> 0 } | p <- xs]
r5Loop :: Int -> Int -> R5 -> [R5] -> [R5]
r5Loop n s q acc = n `seq` s `seq` (if n == 0 then q : R5 s 0 0 0 0 : acc else
  let a = n + 1
      b = n * 2
      c = a + b
      d = n - 1
      p = R5 n a b c d
  in r5Loop (n - 1) (s + a + b + c + d) p (p : acc))
r34Loop :: Int -> R3 -> R4 -> [R3] -> [R4] -> Int
r34Loop n c0 d0 cs ds = n `seq` (if n == 0
  then sum [case c of { R3 u v w -> u + v + w; R3n -> 0 } | c <- c0 : R3 n n n : cs]
       + sum [case d of { R4 u v w x -> u + v + w + x; R4n -> 0 } | d <- d0 : R4 n n n n : ds]
  else let m = n * 2
           c = R3 n m n
           d = R4 n m n m
       in r34Loop (n - 1) c d (c : cs) (d : ds))
r12Loop :: Int -> R1 -> R2 -> [R1] -> [R2] -> Int
r12Loop n a0 b0 as bs = n `seq` (if n == 0
  then sum [case a of { R1 v -> v; R1n -> 0 } | a <- a0 : as]
       + sum [case b of { R2 u v -> u * 10 + v; R2n -> 0 } | b <- b0 : bs]
  else let m = n * 2
           a = R1 m
           b = R2 n m
       in r12Loop (n - 1) a b (a : as) (b : bs))
checkR5Cells :: IO (IO ())
checkR5Cells = do
  let g = compile (\ n -> r5Sum (r5Loop n 0 R5n []))
  _ <- return $! r5Sum (r5Loop 2 0 R5n [])
  return $ do
    s0 <- getStats
    _ <- return $! g 1000
    s1 <- getStats
    let per = (fromIntegral (cellsAllocated s1 - cellsAllocated s0) :: Double) / 1000
    putStrLn $ " strict record cells per element: " ++ show (round per :: Int)

checkDecl :: IO (IO ())
checkDecl = do
  a <- primArrAlloc 8 (0 :: Int)
  b <- primArrAlloc 8 (0 :: Int)
  r <- tryShow (declOne a 5)
  let g = compile declOne
  return $ do
    c <- tryShow (g b 5)
    putStrLn $ "declOne: " ++ r ++ (if c == r then "" else "  compiled: " ++ c)

main :: IO ()
main = do
  let nan = 0 / 0 :: Double
      inf = 1 / 0 :: Double
      nanF = 0 / 0 :: Float
  acts <- sequence
    [ check "castItoi" castItoi [4294967300, -6, 2147483648]
    , check "castUtou" castUtou [4294967300, 6]
    , check "castUtoU" castUtoU [maxBound, 6]
    , check2 "iarith" iarith [(maxBound, 1), (1000000, 1000000), (-5, 3)]
    , check "ineg" ineg [minBound, 5]
    , check "inot" inot [0, -1, maxBound]
    , check2 "ibits" ibits [(0x0f0f0f0f, 0x00ff00ff), (-1, 12345)]
    , check2 "i64arith" i64arith [(maxBound, 1), (4294967296, 3)]
    , check2 "subR" subR [(3, 10), (minBound, 0), (1, minBound)]
    , check2 "subRW" subRW [(3, 1), (0, maxBound)]
    , check2 "subR64" subR64 [(3, 10), (minBound, 0)]
    , check2 "subRW64" subRW64 [(3, 1)]
    , check2 "subLoop" subLoop [(10, 0), (100, 5)]
    , check2 "iquot" iquot [(7, 2), (-7, 2), (7, 0), (minBound, -1), (minBound, 1)]
    , check2 "irem" irem [(7, 2), (-7, 2), (7, 0), (minBound, -1)]
    , check2 "wquot" wquot [(maxBound, 3), (7, 0)]
    , check2 "wrem" wrem [(maxBound, 7), (7, 0)]
    , check2 "wlt" wlt [(1, maxBound), (maxBound, 1)]
    , check2 "shlI" shlI [(1, 0), (1, 31), (1, 32), (1, 33), (3, 40)]
    , check2 "sarI" sarI [(-8, 1), (-8, 31), (-8, 33), (minBound, 32)]
    , check2 "shrW" shrW [(maxBound, 1), (maxBound, 31), (maxBound, 33)]
    , check "shlC" shlC [1, 3, -1]
    , check "sarC" sarC [-1000, 1000, minBound]
    , check "shrC" shrC [maxBound, 12345]
    , check "bitsI" bitsI [0, 1, -1, 0x00f0]
    , check "bitsI64" bitsI64 [0, -1, 0x100000000, 0x00f0]
    , check "i2d" i2d [minBound, -1, 5]
    , check "w2d" w2d [maxBound, 5]
    , check "i642d" i642d [maxBound, -3]
    , check "i2f" i2f [maxBound, -1]
    , check "w2f" w2f [maxBound, 5]
    , check "d2i" d2i [2.5, -2.5, 2147483647.5, 3e9, -3e9, 1e20, inf, -inf, nan]
    , check "f2i" f2i [2.5, -2.5, 3e9, 1e20, nanF]
    , check "f2d" f2d [0.1, nanF]
    , check "d2f" d2f [0.1, 1e300]
    , check "roundD" roundD [2.5, -2.5, 3.5, -0.5, 1e300]
    , check "roundF" roundF [2.5, -2.5, 3.5, -0.5]
    , check "fromFlt" fromFlt [-1.5, 1.5]
    , check "toFlt" toFlt [0xbfc00000, 0x3fc00000]
    , check "dcmp nan 1" (\ k -> dcmp k nan 1) [0 .. 5]
    , check "dcmp nan nan" (\ k -> dcmp k nan nan) [0 .. 5]
    , check "dcmp 1 2" (\ k -> dcmp k 1 2) [0 .. 5]
    , check2 "fcmp" fcmp [(nanF, 1), (1, 2), (2, 2)]
    , check2 "tltI" tltI [(1, 2), (2, 1), (minBound, 0)]
    , check2 "tleW" tleW [(1, maxBound), (maxBound, 1), (3, 3)]
    , check2 "tgeD" tgeD [(nan, 1), (1, 1), (0, 1)]
    , check2 "tneD" tneD [(nan, nan), (1, 1), (0, 1)]
    , check2 "tgtF" tgtF [(nanF, 1), (2, 1), (1, 2)]
    , check "tlitI" tlitI [5, 6, minBound]
    , check "tcallI" tcallI [0, 6]
    , check2 "tdivI" tdivI [(7, 2), (-7, 2), (7, 0)]
    , check2 "tandD" tandD [(0, 2), (0, 1), (1, 2), (nan, 3)]
    , check2 "fadd" fadd [(16777216, 1), (0.1, 0.2)]
    , check "rdW8" rdW8 [0, 1, 2]
    , check "rdI8" rdI8 [0, 1, 2]
    , check "rdI16" rdI16 [0, 1]
    , check "rdI32" rdI32 [0, 1]
    , check "rdInt" rdInt [0, 1]
    , check "rdDbl" rdDbl [1]
    , check "caseDef" caseDef [0 .. 9]
    , check "stubby" stubby [0 .. 6]
    , checkRnf
    , check2 "specLet" specLet [(1, 2), (3, 2), (1, 200)]
    , check2Lazy "specLet lazy" specLet [(1, 2), (3, 2), (1, 200)]
    , check2 "specArg" specArg [(1, 2), (3, 0.5)]
    , check2Lazy "specArg lazy" specArg [(1, 2), (3, 0.5)]
    , check2 "specLetArg" specLetArg [(1, 2), (3, 0.5)]
    , check2Lazy "specLetArg lazy" specLetArg [(1, 2), (3, 0.5)]
    , check2 "probe discard bottom x" specDiscard [(undefined, 200), (error "boom", 200)]
    , check2 "probe forced bottom y" specDiscard [(1, undefined)]
    , check2 "probe one path" specOnePath [(undefined, -1), (undefined, 0), (2, 3)]
    , check2 "probe div by zero unused" specDiv [(5, 0), (minBound, -1), (7, 2)]
    , check2 "probe nest" specNest [(undefined, 200), (1, 2), (3, 0.5)]
    , check2Lazy "probe nest lazy" specNest [(1, 2), (3, 0.5), (1, 200)]
    , check2 "sumLoop" sumLoop [(0, 100000), (5, 0)]
    , checkLoopCells
    , check2 "loopAlloc" (\ n a -> loopAlloc n a []) [(1000, 0), (10, 1)]
    , checkLoopThrow "loopDiv" loopDiv
    , checkLoopThrow "loopErr" loopErr
    , checkLoopHop
    , check2 "pingPong" ping [(1000, 0), (7, 3)]
    , check "sumRec" sumRec [10, 3000]
    , check "evenSum" evenSum [0, 10, 20]
    , checkThrows
    , check "sumRec after throws" sumRec [10, 500]
    , check "deepRec" deepRec [5000]
    , checkDeepThrow
    , check "argRec" argRec [60]
    , check "letForce" letForce [4, 2000]
    , check "letSeq" letSeq [4, 2000]
    , checkLetFirst
    , checkLetRaise
    , check "letPap" letPap [4, 2000]
    , check "letSwap" letSwap [4]
    , check "caseBool" caseBool [5, 8, 20]
    , check "caseTri" caseTri [-3, 0, 5]
    , check "caseJust" caseJust [1, 3, 9]
    , check "caseErr" caseErr [4, 5, 20]
    , check2 "walkLoop" (walkLoop walkCells) [(0, 1000), (5, 0)]
    , check "deepStrict" (\ k -> deepStrict k 0 3) [999]
    , check "rootLoop" (\ n -> rootLoop 0 0 [] n) [0, 5]
    , check "twoErr" (\ n -> twoErr 0 0 n) [5, 2]
    , check "twoErrR" (\ n -> twoErrR 0 0 n) [5, 2]
    , checkLoopThrow "strictRaise" strictRaise
    , check "matchFirst" (\ n -> matchFirst n 0) [4, 0]
    , check "unkLoop" (\ n -> unkLoop (+ 3) 0 n) [5, 0]
    , check "conLoop" (\ n -> conLoop Nothing n) [0, 4]
    , check "sumItems" (\ n -> sumItems 0 [if even k then IA (fromIntegral k) else IB 1.5 (fromIntegral k) | k <- [1 .. n]]) [0, 10]
    , check "caseCons" caseCons [1, 4]
    , check "evalCons" evalCons [1, 4]
    , check "seqCons" seqCons [1, 4]
    , check "unusedBefore" (\ n -> unusedBefore n n 0) [0, 5]
    , check "unusedAfter" (\ n -> unusedAfter n 0 n) [0, 5]
    , check "unusedLocal" (\ n -> unusedLocal (n + 3) n) [0, 5]
    , check "r5Loop" (\ n -> r5Sum (r5Loop n 0 R5n [])) [0, 10]
    , checkR5Cells
    , check "r34Loop" (\ n -> r34Loop n R3n R4n [] []) [0, 4]
    , check "r12Loop" (\ n -> r12Loop n R1n R2n [] []) [0, 4]
    , check2 "laterA" laterA [(1, 6)]
    , checkDecl
    , check2 "ccall" ccall [(3, 4), (1, 1)]
    , check "ccallF" ccallF [0.5]
    , check "ccallI" ccallI [-7, minBound]
    , check "ccallL" ccallL [-5000000000]
    ]
  -- The compiles run in the callback.  The collector and the compile
  -- (jc_rewrite_pap) rewrite under-applied combinators of a graph in
  -- different ways, so the functions that a compile finds depend on whether
  -- a collection came first, i.e., on the heap and on the browser.  One
  -- collection with its reductions here gives the graphs the collector's
  -- form before any compile, in each configuration, so the count of
  -- functions that testwasmjitsem checks is the same in each.
  performGCWithReduction
  inCallback (sequence_ acts)
