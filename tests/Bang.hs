module Bang where
import Control.Exception

(!) :: Int -> Int -> Int
x ! y = x - y

f :: Int -> Int
f !x = x+1

-- Each test binds bang with a bang pattern, and its body raises "body".
-- A bang evaluates the value before the body, so the test prints "forced".
strict :: String -> IO Int -> IO ()
strict name act = do
  r <- try act
  putStrLn $ name ++ ": " ++
    case r of
      Left e | Just (ErrorCall "body") <- fromException e -> "body"
             | otherwise -> "forced"
      Right x -> show x

bang :: Int
bang = error "bang"

body :: Int -> Int
body x = error "body" `seq` x

w :: Int -> Int
w u = body x
  where !x = bang + u

g :: Int -> Int
g !_ = body 0

main = do
  let !a = 1+2
  print a
  print (2 ! 3)
  print (2! 3)
  print (2 !3)
  print (2!3)
  print (f 1)
  strict "let, no bang" (evaluate (let x = bang in body x))
  strict "let" (evaluate (let !x = bang in body x))
  strict "let, unused" (evaluate (let !_x = bang in body 0))
  strict "let, constructor" (evaluate (let !(Just _) = (Nothing :: Maybe Int) in body 0))
  strict "where" (evaluate (w 0))
  strict "do let" (do { let { !x = bang }; _ <- evaluate (body 0); return x })
  strict "argument" (evaluate (g bang))
  strict "lambda" (evaluate ((\ !_ -> body 0) bang))
  strict "case" (evaluate (case bang of !_ -> body 0))
