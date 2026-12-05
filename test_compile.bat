@echo off
REM Test compilation of new font engine and package manager
REM Run from E:\NexOS\NexOS in a WSL or MinGW environment

set CC=x86_64-elf-g++
set CXXFLAGS=-I. -m64 -mno-red-zone -mcmodel=kernel -ffreestanding -fno-exceptions -fno-rtti -fno-stack-protector -fno-pic -fno-pie -fcf-protection=none -fno-asynchronous-unwind-tables -nostdlib -O2 -fno-strict-aliasing -Wall -Wextra -fpermissive -DMINIOS_HAVE_MFORMS=1 -DNexOS_HAVE_MFORMS=1

echo Compiling font_engine.cpp...
%CC% %CXXFLAGS% -Ivendor/freetype-2.13.2/include -Ivendor/harfbuzz-8.5.0/src -c src/gui/font_engine.cpp -o build/font_engine.o

echo Compiling font_config.cpp...
%CC% %CXXFLAGS% -c src/gui/font_config.cpp -o build/font_config.o

echo Compiling pkgmgr.cpp...
%CC% %CXXFLAGS% -c pkgmgr.cpp -o build/pkgmgr.o

echo Done.