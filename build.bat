set PATH=C:\w64devkit\bin;%SystemRoot%\system32

gcc -O2 -ffunction-sections -fdata-sections -c lzfse_src/lzfse_decode.c -o lzfse_decode.o || exit /b 1
gcc -O2 -ffunction-sections -fdata-sections -c lzfse_src/lzfse_decode_base.c -o lzfse_decode_base.o || exit /b 1
gcc -O2 -ffunction-sections -fdata-sections -c lzfse_src/lzfse_fse.c -o lzfse_fse.o || exit /b 1
gcc -O2 -ffunction-sections -fdata-sections -c lzfse_src/lzvn_decode_base.c -o lzvn_decode_base.o || exit /b 1
gcc -O2 -ffunction-sections -fdata-sections -c lzfse_src/lzvn_decode_buffer.c -o lzvn_decode_buffer.o || exit /b 1
gcc -O2 -ffunction-sections -fdata-sections -c miniz_src/miniz_tinfl.c -o miniz_tinfl.o || exit /b 1
gcc -O2 -ffunction-sections -fdata-sections -c miniz_src/zip_decode_buffer.c -o zip_decode_buffer.o || exit /b 1

g++ -std=c++17 -O2 -ffunction-sections -fdata-sections -c carextract.cpp -Ilzfse_src -Iminiz_src -Iextra_src -o carextract.o || exit /b 1

g++ -Wl,--gc-sections -s -o carextract.exe carextract.o lzfse_decode.o lzfse_decode_base.o lzfse_fse.o lzvn_decode_base.o lzvn_decode_buffer.o miniz_tinfl.o zip_decode_buffer.o || exit /b 1

echo Build succeeded: carextract.exe
del *.o
echo deleted objects.
echo Done.