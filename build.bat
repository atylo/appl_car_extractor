@echo off
REM Build script for carextract.exe (run from MSYS2 MinGW64 shell or with gcc/g++ on PATH)
gcc -c lzfse_src/lzfse_decode.c -o lzfse_decode.o || exit /b 1
gcc -c lzfse_src/lzfse_decode_base.c -o lzfse_decode_base.o || exit /b 1
gcc -c lzfse_src/lzfse_fse.c -o lzfse_fse.o || exit /b 1
gcc -c lzfse_src/lzvn_decode_base.c -o lzvn_decode_base.o || exit /b 1
g++ -std=c++17 -O2 -c carextract.cpp -Ilzfse_src -o carextract.o || exit /b 1
g++ -std=c++17 -O2 -o carextract.exe carextract.o lzfse_decode.o lzfse_decode_base.o lzfse_fse.o lzvn_decode_base.o || exit /b 1
echo Build succeeded: carextract.exe
