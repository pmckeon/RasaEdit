# RasaEdit

A world and content editor for Tabula Rasa.

Create, build and explore visually! Save time on constantly reloading the game world to preview an update.

![RasaEdit](screenshot.png)

### AI Coded / Human Verified

> [!NOTE]
> Why AI? I started this project the traditional way and quickly realised that while I could make something functional it was never going to meet the high bar I set for myself. Even with assistance it's taken weeks of debugging, testing and reverse engineering the data structures and rendering to make this a feature complete as possible. I hope that this can also serve as future documentation for other projects that may want to make their own tools.

[![GPLv3 License](https://img.shields.io/badge/License-GPL%20v3-yellow.svg)](https://opensource.org/licenses/)

## Features

- Realm time preview of maps and time of day.
- Create, move and edit creatures, entities and control points interactively.
- Edit Missions, Loot and Crafting recipes.
- Preview and export game assets for editing or import your own.
- Update or preview text for supported languages.
- View and construct UI elements, make new windows and overlays in a WYSIWYG editor.
- Apply updated assets as patches preserving original game data and making undo as easy as deleting a config line.
- Blender plugin: Create, edit and animate models for the game.
- Cross platform



## Documentation

TDB

## Usage

Run **RasaEdit** and goto **File->Open Game Folder...** and point it at the install directory for the game. Selected a map from the **Maps** pane on the right hand side to start editing and previewing content.

In order to see NPCs, creatures and non-static items you need to also open up a World database using **File->Open Server Database...** and navigating to **rasaworld.db** in the Game Server folder or **File->Connect to MySQL Database...**

Once the world database is loaded you will see objects and other data spawn into view for editing.

The workspace is divided into a <code style="color : lightskyblue">CLIENT</code> side and <code style="color : darkorange">SERVER</code> side. For world building you only need to touch the <code style="color : darkorange">SERVER</code> side, <code style="color : lightskyblue">CLIENT</code> is for making game mods and is a very powerful feature that can potentially break your installation so even though safe guards are in place always backup your data first.

## Building

The scripts below find everything themselves - no configuration and no environment variables are needed. The only optional one is
`VCPKG_ROOT`: set it to use a vcpkg clone you already have. The first build compiles every library through vcpkg (several minutes on
Windows, about 20 on Linux); later builds take seconds.

### Windows

Install, if you do not have them:

1. Visual Studio - either [Visual Studio Community](https://visualstudio.microsoft.com/vs/community/) (free) or, without the IDE, the
   free [Build Tools for Visual Studio](https://visualstudio.microsoft.com/visual-cpp-build-tools/), 2022 or later. In the Visual
   Studio Installer choose the **Desktop development with C++** workload; keep its **C++ CMake tools for Windows** and
   **vcpkg package manager** components ticked (they are by default).
2. [Git for Windows](https://git-scm.com/download/win), to get the source (`git clone`); vcpkg uses it too.

Then get the source, and in its folder double-click `build.cmd`, or run it from any terminal:

```
build.cmd
build.cmd package
```

It locates Visual Studio with Microsoft's `vswhere`, loads its compiler environment, uses its CMake and vcpkg, configures the `release`
preset and builds `out\build\release\RasaEdit.exe`; `package` also makes `out\build\release\package\RasaEdit-<version>-windows-x64.zip`.
It waits for a key at the end (set `BUILD_NOPAUSE=1` to skip). By hand, the same steps run in a "Developer PowerShell for VS" (a plain
PowerShell has no compiler environment), with `VCPKG_ROOT` set to a vcpkg folder: `cmake --preset release`, then
`cmake --build out/build/release`.

### Linux

Any 64-bit distribution works. Install the compiler (a C++20 compiler: GCC 13 or newer), CMake 3.21 or newer, Ninja, git, the tools
vcpkg builds libraries with, and the development packages SDL3 builds against. Pick your package manager:

Debian, Ubuntu, Linux Mint, Pop!_OS and others using `apt`:

```
sudo apt install build-essential cmake ninja-build git curl zip unzip tar pkg-config autoconf autoconf-archive automake libtool \
    python3 python3-venv python3-pip nasm bison flex autopoint gettext libltdl-dev perl \
    libx11-dev libxext-dev libxrandr-dev libxcursor-dev libxi-dev libxss-dev libxtst-dev libxkbcommon-dev \
    libwayland-dev wayland-protocols libegl1-mesa-dev libgl1-mesa-dev libdrm-dev libgbm-dev \
    libasound2-dev libpulse-dev libudev-dev libdbus-1-dev libibus-1.0-dev libvulkan-dev mesa-vulkan-drivers
```

Fedora, RHEL-like and others using `dnf`:

```
sudo dnf install gcc gcc-c++ make cmake ninja-build git curl zip unzip tar pkgconf-pkg-config autoconf autoconf-archive automake \
    libtool python3 python3-pip nasm bison flex gettext-devel libtool-ltdl-devel perl \
    alsa-lib-devel pulseaudio-libs-devel libX11-devel libXext-devel libXrandr-devel libXcursor-devel libXi-devel \
    libXScrnSaver-devel libXtst-devel libxkbcommon-devel wayland-devel wayland-protocols-devel mesa-libEGL-devel \
    mesa-libGL-devel libdrm-devel mesa-libgbm-devel systemd-devel dbus-devel ibus-devel vulkan-devel
```

Arch, Manjaro, EndeavourOS and others using `pacman`:

```
sudo pacman -S --needed base-devel cmake ninja git curl zip unzip tar pkgconf autoconf autoconf-archive automake libtool \
    python python-pip nasm bison flex gettext perl alsa-lib libpulse libx11 libxext libxrandr libxcursor libxi libxss libxtst \
    libxkbcommon wayland wayland-protocols mesa libdrm systemd dbus ibus vulkan-headers vulkan-icd-loader
```

openSUSE and others using `zypper`:

```
sudo zypper install gcc-c++ make cmake ninja git curl zip unzip tar pkg-config autoconf autoconf-archive automake libtool \
    python3 python3-pip nasm bison flex gettext-tools perl alsa-devel libpulse-devel libX11-devel libXext-devel \
    libXrandr-devel libXcursor-devel libXi-devel libXss-devel libXtst-devel libxkbcommon-devel wayland-devel \
    wayland-protocols-devel Mesa-libEGL-devel Mesa-libGL-devel libdrm-devel libgbm-devel systemd-devel dbus-1-devel \
    ibus-devel vulkan-devel
```

The `apt` list is tested (Ubuntu 24.04); the others are assembled from the same needs and SDL's own per-distribution lists
([README-linux](https://github.com/libsdl-org/SDL/blob/main/docs/README-linux.md)) and are not tested - if a name differs on your
distribution, its package search finds the equivalent. For other package managers install the equivalents of these.

Then get the source and, in its folder, run:

```
./build.sh
./build.sh package
```

It checks the tools first and, when one is missing, prints the install command above for the package manager it finds; it uses
`VCPKG_ROOT`, else a `vcpkg` on PATH, else clones vcpkg into `out/vcpkg`. It builds `out/build/release/RasaEdit`; `package` also makes
`out/build/release/package/RasaEdit-<version>-linux-x86_64.tar.gz`.

## Requirements

Windows 10 or later (64-bit) with a Vulkan or Direct3D 12 graphics driver, and the Microsoft Visual C++ Redistributable for Visual Studio 2015-2022 (x64), which most PCs already have - if RasaEdit reports a missing `VCRUNTIME140.dll` / `MSVCP140.dll`, install it from Microsoft: https://aka.ms/vs/17/release/vc_redist.x64.exe

Linux: a 64-bit distribution with glibc 2.38 or newer (Ubuntu 24.04, Debian 13, Fedora 39 or later), a Vulkan driver, X11 or Wayland, PulseAudio / PipeWire or ALSA. For Korean, Japanese or Chinese text, a CJK font (e.g. fonts-noto-cjk).

The Blender add-on is `blender/rasaedit_addon.zip` in the package: in Blender, Edit > Preferences > Add-ons > Install from Disk..., then enable "RasaEdit Tabula Rasa models".

## Licence

GPL-3.0-or-later (`LICENSE.txt` in the package). The libraries RasaEdit is built with keep their own licences (`licenses/`). Tabula Rasa's game files are not part of RasaEdit and are not included. On Linux the LGPL libraries (libmariadb.so.3, libmpg123.so) are separate files beside the editor and can be replaced with compatible builds.
