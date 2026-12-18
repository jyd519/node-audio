.PHONY: clean build deploy linux-arm64 linux-x64 linux-amd64 linux-loong64 libwebm x64 win-x86 win-x64 win-x86-noffmpeg win-x64-noffmpeg win-noffmpeg win-all win-build win-deploy

ifeq ($(OS), Windows_NT)
  HOST_OS = windows
  buildtarget = win-x86 win-x64
  deploytarget = win-deploy
else
  UNAME := $(shell uname)
  ifeq ($(UNAME), Linux)
    HOST_OS = linux
    OS = linux
    buildtarget = linux-x64 linux-arm64 # linux-loong64
    deploytarget = linux-deploy
  else
    HOST_OS = mac
    OS = mac
    buildtarget = mac-x64 mac-arm64
    deploytarget = mac-deploy
  endif
endif

ARM64FLAGS=CC=aarch64-linux-gnu-gcc CXX=aarch64-linux-gnu-g++
LA64FLAGS=CC=loongarch64-linux-gnu-gcc CXX=loongarch64-linux-gnu-g++

FFMPEG_AMD64?=/opt/ffmpeg-n6.1-latest-linux64-lgpl-shared-6.1
FFMPEG_ARM64?=/opt/ffmpeg-n6.1-latest-linuxarm64-lgpl-shared-6.1

ifeq ($(HOST_OS), windows)
  ifdef FFMPEG_X86
    ifndef FFMPEG_WIN32
      FFMPEG_WIN32 := $(FFMPEG_X86)
    endif
  endif
  ifdef FFMPEG_X64
    ifndef FFMPEG_WIN64
      FFMPEG_WIN64 := $(FFMPEG_X64)
    endif
  endif
  ifdef FFMPEG_ROOT
    ifndef FFMPEG_WIN32
      FFMPEG_WIN32 := $(FFMPEG_ROOT)
    endif
    ifndef FFMPEG_WIN64
      FFMPEG_WIN64 := $(FFMPEG_ROOT)
    endif
  endif
  FFMPEG_WIN32 ?= C:\dev\cpp\FFmpeg\out\ffbuild
  FFMPEG_WIN64 ?= C:\dev\cpp\FFmpeg\out\ffbuild64
  FFMPEG_WIN32 := $(patsubst %/,%,$(patsubst %\,%,$(FFMPEG_WIN32)))
  FFMPEG_WIN64 := $(patsubst %/,%,$(patsubst %\,%,$(FFMPEG_WIN64)))

  ELECTRON_MIRROR ?= https://electronjs.org/headers
  export ELECTRON_MIRROR
  ELECTRON_VERSION ?= 20.3.12
  ENABLE_FFMPEG ?= ON
endif


build: $(buildtarget)


deploy: $(deploytarget)


linux-x64:
		conan install -of "out/amd64" --build=missing -s build_type=Release .
		FFMPEG_ROOT="$(FFMPEG_AMD64)" \
								PKG_CONFIG_PATH="$(FFMPEG_AMD64)/lib/pkgconfig:." \
								cmake-js -O "out/amd64" -B Release --CDCMAKE_TOOLCHAIN_FILE=conan_toolchain.cmake \
								--CDENABLE_FFMPEG=ON --CDCMAKE_POLICY_DEFAULT_CMP0091=NEW --CDCMAKE_BUILD_TYPE=Release --target audio
							cmake-js build -O out/amd64 --target webmdll



linux-arm64:
	conan install -of "out/arm64" --build=missing -s build_type=Release -pr:a arm64	.
	FFMPEG_ROOT=$(FFMPEG_ARM64) \
							PKG_CONFIG_PATH="$(FFMPEG_AMD64)/lib/pkgconfig:." \
							cmake-js configure\
							--CDCMAKE_TOOLCHAIN_FILE=`pwd`/toolchains/linux-arm64-toolchain.cmake \
							--CDCMAKE_LIBRARY_ARCHITECTURE=aarch64-linux-gnu \
							--CDCMAKE_LIBRARY_PATH=/usr/lib/aarch64-linux-gnu \
							-a arm64 -O ./out/arm64
							cmake-js build -a arm64 -O out/arm64 --target audio
							cmake-js build -a arm64 -O out/arm64 --target webmdll


linux-loong64:
	cmake-js rebuild \
							--CDCMAKE_TOOLCHAIN_FILE=`pwd`/toolchains/linux-loong64-toolchain.cmake \
							--CDENABLE_FFMPEG=on --CDENABLE_FFMPEG_FULL=off \
							--CDCMAKE_LIBRARY_ARCHITECTURE=loongarch64-linux-gnu \
							-a loong64 -O ./out/loong64
	cmake-js rebuild \
							--CDCMAKE_TOOLCHAIN_FILE=`pwd`/toolchains/linux-loong64-toolchain.cmake \
							--CDENABLE_FFMPEG=off --CDENABLE_FFMPEG_FULL=off \
							--CDCMAKE_LIBRARY_ARCHITECTURE=loongarch64-linux-gnu \
							-a loong64 -O ./out/loong64

mac-arm64:
	conan install . -of build/deps-arm64 --build=missing -s arch=armv8
	cmake-js rebuild \
		--CDCMAKE_TOOLCHAIN_FILE=`pwd`/build/deps-arm64/conan_toolchain.cmake \
		--CDENABLE_FFMPEG=ON \
		-a arm64 -O ./out/arm64


mac-x64:
	conan install . -of build/deps-x64 --build=missing -s arch=x86_64
	cmake-js rebuild \
		--CDCMAKE_TOOLCHAIN_FILE=`pwd`/build/deps-x64/conan_toolchain.cmake \
		--CDENABLE_FFMPEG=ON \
		-a x64 -O ./out/x64


mac-deploy:
	strip -x -S ./bin/x64/*.node 
	strip -x -S ./bin/arm64/*.node 
	scp -r ./bin/x64/audio.node  root@172.16.21.222:/var/ata/joytest/DEV/osx/audio-x64.node
	scp -r ./bin/x64/audio-noffmpeg.node  root@172.16.21.222:/var/ata/joytest/DEV/osx/audio-noffmpeg-x64.node
	scp -r ./bin/arm64/audio.node  root@172.16.21.222:/var/ata/joytest/DEV/osx/audio-arm64.node
	scp -r ./bin/arm64/audio-noffmpeg.node  root@172.16.21.222:/var/ata/joytest/DEV/osx/audio-noffmpeg-arm64.node

mac-ffmpeg:
	tar --exclude=libwebm.dylib --exclude=audio.node -cvJf ffmpeg-darwin-x64.tar.xz -C out/x64/Release/ .
	tar --exclude=libwebm.dylib --exclude=audio.node -cvJf ffmpeg-darwin-arm64.tar.xz -C out/arm64/Release/ .
	scp -r ffmpeg*.xz  root@172.16.21.222:/var/ata/joytest/DEV/ffmpeg/


linux-deploy:
	mkdir -p linux-amd64
	mkdir -p linux-arm64
	cp ./bin/amd64/libwebm.so ./linux-amd64/libwebm.so
	cp ./bin/amd64/audio.node ./linux-amd64/
	strip -s linux-amd64/*
	cp ./bin/arm64/libwebm.so ./linux-arm64/libwebm.so
	cp ./bin/arm64/audio.node ./linux-arm64/
	/usr/bin/aarch64-linux-gnu-strip -s linux-arm64/*
	# cp ./bin/loong64/libwebm.so ./linux-loong64/libwebm.so
	# cp ./bin/loong64/*.node ./linux-loong64/
	# loongarch64-linux-gnu-strip -s linux-loong64/*
	scp -r ./linux-amd64  root@172.16.21.222:/var/ata/joytest/DEV/
	scp -r ./linux-arm64  root@172.16.21.222:/var/ata/joytest/DEV/
	# scp -r ./linux-loong64  root@172.16.21.222:/var/ata/joytest/DEV/

define win_build_rule
	conan install -of "$(1)" --build=missing -s compiler.runtime=static -s build_type=Release -s arch=$(2) .
	cmake-js configure --runtime=electron -v $(ELECTRON_VERSION) -a $(3) -O "$(1)" --CDCMAKE_TOOLCHAIN_FILE=conan_toolchain.cmake --CDENABLE_FFMPEG=$(4) --CDFFMPEG_ROOT="$(5)"
	cmake --build "$(1)" --config Release
endef

win-x86: export FFMPEG_ROOT := $(FFMPEG_WIN32)
win-x86:
	$(call win_build_rule,out/build32,x86,x86,$(ENABLE_FFMPEG),$(FFMPEG_WIN32))

win-x64: export FFMPEG_ROOT := $(FFMPEG_WIN64)
win-x64:
	$(call win_build_rule,out/build64,x86_64,x64,$(ENABLE_FFMPEG),$(FFMPEG_WIN64))

win-x86-noffmpeg:
	$(call win_build_rule,out/build32,x86,x86,OFF,$(FFMPEG_WIN32))

win-x64-noffmpeg:
	$(call win_build_rule,out/build64,x86_64,x64,OFF,$(FFMPEG_WIN64))

win-noffmpeg: win-x86-noffmpeg win-x64-noffmpeg

win-all: win-x86 win-x64 win-x86-noffmpeg win-x64-noffmpeg

win-build:
	cmake --build "out/build32" --config Release
	cmake --build "out/build64" --config Release

win-deploy:
	powershell -ExecutionPolicy Bypass -File publish.ps1

clean:
ifeq ($(HOST_OS), windows)
	cmake -E rm -rf out/build32 out/build64 build
else
	rm -rf libwebm/
	rm -rf build/
endif


tar:
	patchelf --set-rpath '$$ORIGIN:$$ORIGIN/..' $(FFMPEG_AMD64)/bin/ffmpeg
	patchelf --set-rpath '$$ORIGIN:$$ORIGIN/..' $(FFMPEG_AMD64)/bin/ffprobe
	patchelf --set-rpath '$$ORIGIN:$$ORIGIN/..' $(FFMPEG_ARM64)/bin/ffmpeg
	patchelf --set-rpath '$$ORIGIN:$$ORIGIN/..' $(FFMPEG_ARM64)/bin/ffprobe
	cp $(FFMPEG_AMD64)/LICENSE.txt $(FFMPEG_AMD64)/lib/ffmpeg.LICENSE.txt
	cp $(FFMPEG_ARM64)/LICENSE.txt $(FFMPEG_ARM64)/lib/ffmpeg.LICENSE.txt
	tar --exclude=pkgconfig -cvJf  ffmpeg-linux-amd64.tar.xz -C $(FFMPEG_AMD64)/lib .  -C $(FFMPEG_AMD64)/bin ffmpeg ffprobe
	tar --exclude=pkgconfig -cvJf  ffmpeg-linux-arm64.tar.xz -C $(FFMPEG_ARM64)/lib .  -C $(FFMPEG_ARM64)/bin ffmpeg ffprobe
