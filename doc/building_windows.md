# Build instructions for Windows

This page describes the steps to build the Rekindled Viewer for Windows. It is Firestorm's build page, changed where Rekindled differs.

> [!WARNING]
> Compiling the viewer on your own is not supported, and Rekindled is not a Firestorm product: please do not take Rekindled build problems to the Firestorm project. Nobody has tried these steps from scratch on another machine yet, so expect to find gaps.

> [!IMPORTANT]
> Only 64bit builds are possible.

## Install required development tools

This is needed for compiling any viewer based on the Linden Lab open source code and only needs to be done once.

All installations are done with default settings (unless told explicitly) - if you change that, you're on your own!

### Windows

- Install Windows 10/11 64bit using your own product key

### Microsoft Visual Studio 2022

- Install Visual Studio 2022
  - Run the installer as Administrator (right click, "Run as administrator")
  - Check "Desktop development with C++" on the "Workloads" tab.
  - All other workload options can be unchecked

> [!TIP]
> If you don't own a copy of a commercial edition of Visual Studio 2022 (e.g. Professional), you might consider installing the [Community version](https://visualstudio.microsoft.com/free-developer-offers)

### Command Prompt vs Powershell
- Make sure that you use the Windows Command Prompt / Terminal (cmd.exe) and not Powershell or it won't detect the Visual Studio build tools properly.

### Git

-  If you prefer having a GUI for Git, download and install [TortoiseGit 2.17.0 or newer](https://tortoisegit.org) (64bit)
  - Note: No option available to install as Administrator
  - Use default options (path, components etc.) for Tortoise Git itself
  - At some point, it will ask you to download and install Git for Windows
    - You can install with default options **EXCEPT** when it asks for "Configuring the line endings conversion": You **MUST** select "Checkout as-is, commit as-is" here!

- If you prefer command line tools, you can also use and install the official [Git for Windows](https://git-scm.com/downloads/win).
  - Uncheck "associate .sh files to be run with bash"
  - Choose a good text editor such as VS Code or Sublime Text when asked to
  - Select "Let Git decide the name of the initial branch"
  - Select "Git from the command line and also from 3rd party software"
  - Select "Use External SSH"
  - Select "Use the native Windows Secure Channel library"
  - Select "Checkout as-is, commit as-is" for line endings conversion.
  - Select "Use Windows' default console window"
  - Select "Fast-forward or merge"
  - Select "Git Credential Manager"
  - Check "Enable file system caching"
  - Once installed, ensure that the git directory (C:\Program Files\Git\cmd) is in your PATH.

### CMake

- Download and install at least [CMake 4.1.2](http://www.cmake.org/download)
  - Note: No option available to install as Administrator
  - At the "Install options" screen, select "Add CMake to the system PATH for all users"
  - For everything else, use the default options (path, etc.)
  - Make sure that the following directory was added to your path:
    For the 32bit version:
    `C:\Program Files (x86)\CMake\bin`
    For the 64bit version:
    `C:\Program Files\CMake\bin`

### Cygwin

- Download and install [Cygwin 64](http://cygwin.com/install.html) (64bit)
  - Run the installer as Administrator (right click, "Run as administrator")
  - Use default options (path, components etc.) *until* you get to the "Select Packages" screen
  - Add additional packages:
    - Devel/patch
  - Use default options for everything else
  - Make sure that the following directory was added to your path and that it is placed before "%SystemRoot%\system32" but after CMake path (in case you installed CMake in Cygwin):
    `C:\Cygwin64\bin`

> [!NOTE]
> The Cygwin terminal is only needed for testing. All commands for actually building the viewer will be run from the Windows command shell.

### Python

- Download and install the most recent version of [Python 3](https://www.python.org/downloads/windows)
  - Run the installer as Administrator (right click, “Run as administrator”)
  - Tick "Add Python 3.10 to PATH"
  - Choose the "Customize Installation" option.
    - Make sure that "pip" is ticked.
    - "Documentation", "tcl/tk and IDLE", "Python test suite" and "py launcher" are not needed to compile the viewer but can be selected if you wish.
    - On the next screen, the correct options should already be ticked.
    - Set custom install location to: `C:\Python3`
  - Make sure that the following directory was added to your path: `C:\Python3`

> [!TIP]
> On Windows 10/11, you also might want to disable the app alias for Python. Open the Windows settings app, search for "Manage app execution aliases" and disable the alias for "python3.exe"

### Intermediate check

Confirm things are installed properly so far by opening a Cygwin terminal and enter:

```
cmake --version
git --version
python --version
pip --version
```

If they all report sensible values and not "Command not found" errors, then you are in good shape.

### Optional: Set up a Python virtual environment

If you do not want to install the required Python packages into the default Python directory, you can optionally create a virtual environment.

- Create the Python Virtual Environment (only once). Open Windows Command Prompt and navigate to the directory where you want to install the virtual environment. To create the virtual environment, enter:
  `python -m venv <env_name>` (`<env_name>` is a placeholder for the name you want to use for the virtual environment)
- Activate the virtual environment by typing:
  `<env_name>\Scripts\activate.bat`
- Activate the virtual environment each time you want to build.
- Type all the subsequent commands in this virtual environment.
- In case of issue or Python update, you can delete this directory for the virtual environemt and create a new one again.

### Set up Autobuild

- Install Autobuild
  - Open Windows Command Prompt
  - If you created a Python virtual environment earlier, activate it
  - Enter: <code>pip install llbase autobuild llsd</code>
  - **Earlier versions of Autobuild could be made to work by just putting the source files into your path correctly; this is no longer true - Autobuild _must_ be installed as described here.**
- Set environment variable AUTOBUILD_VSVER to 170 (170 = Visual Studio 2022).
- Check Autobuild version to be "autobuild 3.8" or higher:
  `autobuild --version`

### NSIS

- If you plan to package the viewer and create an installer file, you must install the NSIS from the [official website](https://nsis.sourceforge.io).
- Not required unless you need to build an actual viewer installer for distribution, or change the NSIS installer package logic itself
  
## Setup viewer build variables

In order to make it easier to build collections of related packages (such as the viewer and all the library packages that it imports) with the same compilation options, Autobuild expects a file of variable definitions. This can be set using the environmenat variable AUTOBUILD_VARIABLES_FILE.

- Clone the build variables repository: 
  `git clone https://github.com/FirestormViewer/fs-build-variables.git <path-to-your-variables-file>`
- Set the environment variable AUTOBUILD_VARIABLES_FILE to
  `<path-to-your-variables-file>\variables`

## Configure Visual Studio 2022 (optional)

- Start the IDE
- Navigate to **Tools** > **Options** > **Projects and Solutions** > **Build and Run** and set **maximum number of parallel projects builds** to **1**.

## Set up your source code tree

Plan your directory structure ahead of time. If you are going to be producing changes or patches you will be cloning a copy of an unaltered source code tree for every change or patch you make, so you might want to have all this work stored in its own directory. If you are a casual compiler and won't be producing any changes, you can use one directory. For this document, it is assumed that you created a folder c:\firestorm.

```
c:
cd \firestorm
git clone https://github.com/LuvinkaRekindled/rekindled-viewer.git
```

## Prepare third party libraries

Most third party libraries needed to build the viewer are downloaded for you and installed into the build directory. Rekindled uses the open source configuration (ReleaseFS_open): no Kakadu, no Havok, and no FMOD (audio is OpenAL Soft). The libraries below are the ones you have to prepare yourself.

### Vulkan SDK (required)

Install the [Vulkan SDK](https://vulkan.lunarg.com) from LunarG, including its glslang and SPIRV-Tools libraries. The releases are built with 1.4.363. The examples below assume it is in `C:\VulkanSDK\1.4.363.0`.

### OpenAL Soft (required: change one entry)

`autobuild.xml` names a Windows OpenAL package in a folder on the original build machine, so configuring fails until you point the entry somewhere else. The simplest choice is the public OpenAL Soft 1.24.2 package (the Linux releases use 1.24.2):

```
c:
cd \firestorm\rekindled-viewer
copy autobuild.xml my_autobuild.xml
set AUTOBUILD_CONFIG_FILE=my_autobuild.xml
autobuild installables edit openal platform=windows64 hash=8ad24fba1191c9cb0d2ab36e64b04b4648a99f43 url=https://github.com/secondlife/3p-openal-soft/releases/download/v1.24.2-r1/openal-1.24.2-r1-windows64-13245988487.tar.zst
```

The Windows releases use a locally built 1.24.3, which adds a Bluetooth headset to the device list when it is switched on after the viewer started. With 1.24.2 you do not get that. A current Windows build with 1.24.2 has not been tried.

> [!NOTE]
> Keep the change in `my_autobuild.xml` so you never commit it, and set `AUTOBUILD_CONFIG_FILE` again in every new terminal.

### AMD FidelityFX SDK (optional: the FSR upscaler)

Without it the viewer builds and runs, but has no FSR upscaling. It is built to static libraries from the source of version 1.1.4:

```
c:
cd \firestorm
git clone --branch v1.1.4 https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK.git FidelityFX-SDK-1.1.4
cmake -S FidelityFX-SDK-1.1.4\sdk -B ffx-sdk-build -G "Visual Studio 17 2022" -A x64 -DFFX_API_BACKEND=VK_X64 -DFFX_ALL=OFF -DFFX_SSSR=ON -DFFX_DENOISER=ON -DFFX_FSR3UPSCALER=ON -DFFX_AUTO_COMPILE_SHADERS=ON
cmake --build ffx-sdk-build --config Release
```

The Vulkan SDK must be installed first (its installer sets the `VULKAN_SDK` variable).

### NVIDIA DLSS SDK (optional: local builds only)

The neural rendering option needs NVIDIA's SDK and is never part of a release. See the table in the [README](../README.md#building).

## Configuring the viewer

Open the Windows command prompt. Configuring takes two steps: autobuild sets up the Firestorm part, then CMake turns the Vulkan renderer on.

```
c:
cd \firestorm\rekindled-viewer
set AUTOBUILD_CONFIG_FILE=my_autobuild.xml
autobuild configure -A 64 -c ReleaseFS_open -- --avx2 --package
cd build-vc170-64
cmake . -DUSE_VULKAN:BOOL=ON -DVULKAN_SDK_DIR=C:/VulkanSDK/1.4.363.0 -DFFX_SDK_DIR=C:/firestorm/FidelityFX-SDK-1.1.4 -DVIEWER_CHANNEL=Rekindled-MyBuild
cd ..
```

Leave out `-DFFX_SDK_DIR` if you did not build the FidelityFX SDK. The released Windows builds are configured with `--avx2`; leave it out if your processor does not have AVX2.

> [!TIP]
> Configuring the viewer for the first time will take some time to download all the required third-party libraries. The download progress is hidden by default. If you want to watch the download progress, you can use the verbose option to display a more detailed output:
> `autobuild configure -A 64 -v -c ReleaseFS_open`

### Configuration switches

There are a number of switches you can use to modify the configuration process. The autobuild switches go after `--`.

- **-A \<architecture\>** sets the target architecture. Use `-A 64`.
- **--avx** will enable AVX optimizations for AVX-enabled CPUs. Mutually exclusive with --avx2.
- **--avx2** will enable AVX2 optimizations for AVX2-enabled CPUs. Mutually exclusive with --avx.
- **--clean** will cause autobuild to remove any previously compiled objects and fetched packages. It can be useful if you need to force a reload of all packages.
- **--package** makes sure all files are copied into the viewer's output directory. You won't be able to start your compiled viewer without it.
- **-DLL_TESTS:BOOL=\<bool\>** controls if the tests are compiled and run. The configure script already turns them off.

The channel (the viewer's name) is set in the CMake step with `-DVIEWER_CHANNEL=Rekindled-<name>`. Do not use `--chan`, which puts "Firestorm-" in front of the name.

## Building the viewer

There are two ways to build the viewer: Via Windows command line or from within Visual Studio.

### Building from the Windows command line

Make sure that you are using the Windows Command Prompt / Terminal (cmd.exe) and not Powershell.

In a new terminal, set the OpenAL change again first:

`set AUTOBUILD_CONFIG_FILE=my_autobuild.xml`

Then run the Autobuild build command, with the same architecture parameter you used while [configuring the viewer](#configuring-the-viewer). Keep `--no-configure`: without it autobuild configures again and resets the channel.

`autobuild build -A 64 -c ReleaseFS_open --no-configure`

Compiling will take quite a bit of time.

The installer is made only if [NSIS](#nsis) is installed. Set `RK_SKIP_INSTALLER=1` to skip it anyway.

### Building from within Visual Studio

Inside the source folder, you will find a folder named build-vc170-64. Inside it is the Visual Studio solution file, called Firestorm.sln.

- Double-click Firestorm.sln to open the solution in Visual Studio.
- From the menu, choose Build -> Build Solution
- Wait until the build is finished

### Running your build

Run `rekindled-bin.exe` from `build-vc170-64\newview\Release`.

## Troubleshooting

### SystemRootsystem32: unbound variable

When trying to execute the Autobuild build command, you might encounter an error similar to

`../build.cmd.sh line 200: SystemRootsystem32: unbound variable`

This error is caused by the order of the items in the Windows "path" environment variable. Autobuild exports all paths set in the "path" environment variable into Cygpath names and variables. Since these Windows "paths" can also contain variables like %SystemRoot% and they can also depend on each other, it is important to keep the dependency order intact. Example:

```
%SystemRoot%
%SystemRoot%\system32
%SystemRoot%\System32\Wbem
```

Make sure the ones mentioned are the first items set in the "path" environment variable.
