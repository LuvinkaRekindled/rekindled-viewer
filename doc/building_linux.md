# Build instructions for Linux

This page describes the steps to build the Rekindled Viewer for Linux. It is Firestorm's build page, changed where Rekindled differs.

> [!WARNING]
> Compiling the viewer on your own is not supported, and Rekindled is not a Firestorm product: please do not take Rekindled build problems to the Firestorm project. Nobody has tried these steps from scratch on another machine yet, so expect to find gaps.

The releases are built on this system:
- Ubuntu 24.04 LTS (x86_64) - fully upgraded
- GCC 14
- 16GB or more RAM ([Low Memory Caution](#common-issuesbugsglitches-and-solutions))
- 64GB hard drive space
- 4 or more core CPU (you could get by with 2 cores, but the process will take much longer)

It is recommended that you use a virtual machine for compiling, ensuring the guest can meet the hardware requirements.

This procedure may or may not work on other Linux distributions (or you might need to adjust some of the package names to suit the distribution you are using).

> [!WARNING]
> A viewer built on Ubuntu 24.04 needs glibc 2.39 or newer to run. Building on a newer distribution raises that requirement.

> [!IMPORTANT]
> Only 64 bit builds are possible.

## Establish your programming environment

This only needs to be done once.

### Create your source tree

Typically, Linux source code is stored in a src directory in your home directory. So: `mkdir ~/src`

### Install required packages

```
sudo apt install build-essential gcc-14 g++-14 cmake ninja-build pkg-config git rsync curl wget zstd bzip2 unzip xz-utils file \
  python3-venv python3-pip python3-setuptools mesa-common-dev libgl1-mesa-dev libglu1-mesa-dev libxinerama-dev libxrandr-dev \
  libxrender-dev libxi-dev libxext-dev libxcursor-dev libx11-dev libxkbcommon-dev libwayland-dev libpulse-dev libasound2-dev \
  libfreetype-dev libfontconfig1-dev libdbus-glib-1-dev libgtk-3-dev zlib1g-dev libvulkan-dev glslang-dev spirv-tools spirv-headers
```

### Set up a Python virtual environment

Ubuntu 24.04 does not let `pip` install into the system Python, so use a virtual environment.

- Create the Python virtual environment (only once):
  `python3 -m venv ~/src/.venv`
- Activate the virtual environment each time you want to build:
  `source ~/src/.venv/bin/activate`
- Type all the subsequent commands in this virtual environment.
- In case of issue or Python update, you can delete the .venv directory and create a new virtual environment again.

### Install Autobuild

Autobuild is a Linden Lab resource that does all the hard work. With the virtual environment activated:

```
pip install --upgrade pip
pip install llbase autobuild llsd
```

Check Autobuild version to be "autobuild 3.9.3" or higher: `autobuild --version`

## Download the source code

There are two required repositories, the viewer itself and the build variables.

### Clone the viewer

```
cd ~/src
git clone https://github.com/LuvinkaRekindled/rekindled-viewer.git
```

This will create a folder called rekindled-viewer and add all the source files. The rest of this document assumes that folder.

### Clone the Autobuild build variables

Autobuild uses a separate file to control compiler options, switches, and the like for different configurations.

```
cd ~/src
git clone https://github.com/FirestormViewer/fs-build-variables.git
```

## Prepare Rekindled's extra libraries

OpenAL Soft needs nothing from you: autobuild downloads it.

### Vulkan headers (required)

The headers in Ubuntu 24.04's `libvulkan-dev` are too old for the renderer. Get the ones the releases are built with:

```
cd ~/src
git clone --branch v1.4.363 https://github.com/KhronosGroup/Vulkan-Headers.git
```

### AMD FidelityFX SDK (optional: the FSR upscaler)

Without it the viewer builds and runs, but has no FSR upscaling. The SDK's shader compiler is a Windows program, so you first need the SDK built on Windows (see the [Windows page](building_windows.md#amd-fidelityfx-sdk-optional-the-fsr-upscaler)). Copy from there the `FidelityFX-SDK-1.1.4/sdk` folder and the build's `src/backends/shaders/vk` folder, then:

```
mkdir -p ~/ffx
cp -r /path/to/FidelityFX-SDK-1.1.4/sdk ~/ffx/sdk
cp -r /path/to/ffx-sdk-build/src/backends/shaders/vk ~/ffx/gen
export CC=gcc-14 CXX=g++-14
python3 ~/src/rekindled-viewer/indra/llrender/ffx-linux/patch_sdk.py ~/ffx/sdk
cmake -S ~/src/rekindled-viewer/indra/llrender/ffx-linux -B ~/ffx/build -DFFX_SDK_DIR=$HOME/ffx/sdk -DFFX_GEN_DIR=$HOME/ffx/gen -DCMAKE_BUILD_TYPE=Release
cmake --build ~/ffx/build -j8
```

`patch_sdk.py` changes the copy of the SDK for Linux. The viewer looks for the libraries in `~/ffx`; use `-DFFX_LINUX_DIR=<folder>` in the CMake step below if you put them elsewhere.

## Configure and build

### Configuring the viewer

Configuring takes two steps: autobuild sets up the Firestorm part, then CMake turns the Vulkan renderer on.

```
export AUTOBUILD_VARIABLES_FILE=$HOME/src/fs-build-variables/variables
export CC=gcc-14 CXX=g++-14
cd ~/src/rekindled-viewer
autobuild configure -A 64 -c ReleaseFS_open
cd build-linux-x86_64
cmake . -DAUTOBUILD_EXECUTABLE=$(which autobuild) -DUSE_VULKAN:BOOL=ON -DVULKAN_INCLUDE_DIR=$HOME/src/Vulkan-Headers/include -DVIEWER_CHANNEL=Rekindled-MyBuild
```

You can add the `AUTOBUILD_VARIABLES_FILE` line to `~/.bashrc` or `~/.profile` so it is run automatically.

### Configuration Switches

The autobuild switches go after `--`, for example `autobuild configure -A 64 -c ReleaseFS_open -- --clean`.

- **-A \<architecture\>** sets the target architecture. Use `-A 64`.
- **--avx** will enable AVX optimizations for AVX-enabled CPUs. Mutually exclusive with --avx2. The released Linux builds use neither.
- **--avx2** will enable AVX2 optimizations for AVX2-enabled CPUs. Mutually exclusive with --avx.
- **--clean** will cause autobuild to remove any previously compiled objects and fetched packages. It can be useful if you need to force a reload of all packages
- **--package** makes sure all files are copied into the viewer's output directory and makes a compressed archive of the finished viewer. Enabled by default, you would have to use **-DPACKAGE:BOOL=Off** to disable it
- **-DLL_TESTS:BOOL=\<bool\>** controls if the tests are compiled and run. The configure script already turns them off.

The channel (the viewer's name) is set in the CMake step with `-DVIEWER_CHANNEL=Rekindled-<name>`. Do not use `--chan`, which puts "Firestorm-" in front of the name.

The first time you configure, several additional files will be downloaded from Firestorm and Second Life sources. These are mostly binary packages maintained outside the viewer development itself. And if you use the `--clean` switch, you will re-download them all.

## Compiling the viewer

```
cd ~/src/rekindled-viewer/build-linux-x86_64
cmake --build . -j8 --target llpackage
```

Compiling can take quite a bit of time depending on your computer's processing power. Use a smaller number than `-j8` if you run out of memory.

> [!TIP]
> You can set the XZ_DEFAULTS variable to -T0 to use all available CPU cores to create the .tar.xz file. This can significantly reduce the time needed to create the archive, but it will use a lot more memory:
> ```
> export XZ_DEFAULTS="-T0"
> ```

### Copy out of the guest

If you build the viewer using a virtual machine (guest), you will need to copy the viewer files over to your host or to a different machine in order to use the viewer. Your guest may not have sufficient resources to run the viewer. The rsync program can make copying easy and accurate. And if you build the viewer again, the options included in the command example will cause rsync to only copy the new files, cutting down on the time needed to copy.

The build process created a ready-to-use viewer as well as a compressed archive. The archive can be copied or moved to any shared filesystem, such as a flash or cloud drive, and it could be installed or extracted in the same manner as is the official release.

```
cp ~/src/rekindled-viewer/build-linux-x86_64/newview/Rekindled*.tar.* /path/to/shared/drive
```

or
```
mv ~/src/rekindled-viewer/build-linux-x86_64/newview/Rekindled*.tar.* /path/to/shared/drive
```

When copying the ready-to-run folders and files, use

```
rsync -rptgoDLK --update --progress ~/src/rekindled-viewer/build-linux-x86_64/newview/packaged/* /path/to/destination
```

Using rsync has the advantage of updating the destination, replacing only those files that changed or are missing, which takes much less time than copying and replacing every file.

## Running your newly built viewer

### Running from a menu item

Create the desktop launcher after copying to the destination machine

```
cd /path/to/rekindled
etc/refresh_desktop_app_entry.sh
```

Then open your applications menu and look in the Internet or Network branch for the viewer's launcher.

### Running from command line or file browser

```
cd /path/to/rekindled
./rekindled
```

## Troubleshooting

### Handling problems

If you encounter errors or run into problems, please first double check that you followed the steps correctly. One typo can break it. Then, check whether someone else already had the same issue. A solution might be known already.

For the parts shared with Firestorm, the [Firestorm Self Compilers](https://tinyurl.com/firestorm-self-compilers) group is free to join. It does not support Rekindled.

### Common issues/bugs/glitches and solutions

- **Virtual memory exhausted, c++ fatal error, or similar out-of-memory issues** may occur if you are building the viewer for the first time, or re-building after a very large set of changes were added. Sometimes restarting the build command will let you recover, sometimes you have to restart the build system. To avoid that from happening, add ram to your virtual environment, or add swap space, something on the order of 10GB or more. As well, reducing the number of CPU cores assigned, down to 4 or less, will lower ram usage.
- **Missing libraries/applications/packages:** This may occur if you did not or could not install the packages shown above, or are attempting to use this procedure with a different Linux OS, or are attempting to build a 32-bit viewer. Start over, making sure you are using the right OS, reinstall all packages as listed, and do not attempt to make a 32-bit viewer.
- **SDL2:** Currently the SDL2 install/update process has a problem if the SDL2 files already exist. The workaround is to delete those files:
```
rm -rf ../build-linux-x86_64/packages/include/SDL2/
rm -rf ../build-linux-x86_64/packages/docs/SDL/
rm ../build-linux-x86_64/packages/LICENSES/SDL.txt
rm ../build-linux-x86_64/packages/lib/release/*SDL*
```
- **No sounds:** The viewer will try to use whatever sound service you have running, but might need a little coaxing. Read through the `rekindled` script inside the program directory, you will find various commented options. Uncommenting one or more may help restore sound. Refer also to the README-linux.txt and README-linux-voice.txt files in the program directory.
- **Voice won't connect:** Refer to **[this link](https://wiki.firestormviewer.org/fs_voice#linux)** or the relevant link on **[this page](https://wiki.firestormviewer.org/linux)** to make needed adjustments to your computer and/or the SLVoice files.
