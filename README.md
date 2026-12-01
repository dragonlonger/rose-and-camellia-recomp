# Rose & Camellia Recomp · 蔷薇与椿

The Nintendo Switch game Rose & Camellia Collection runs in a native Windows x64 host using static recompilation and a Vulkan backend. This is an unofficial source preview. Bring the base game's own extracted ExeFS and RomFS. The project builds the game library locally from those files.

## Preview status

- Windows x64 reached the title screen, the tutorials, and the first story duel's victory screen.
- The SDL virtual Joy-Con fixture delivered separate left and right gyro samples. It was used to land a hit, complete the dodge tutorial, and win the first story duel.
- Physical Bluetooth Joy-Con, the rest of the campaign, and game updates are pending verification.

## Build on Windows

Use an x64 CPU with AVX2, a Vulkan 1.3 driver, and [MSYS2](https://www.msys2.org/). Use a short checkout path without spaces. Install 64-bit Python 3.12 for Windows, including the `py` launcher.

1. In a Windows terminal at the repository root, create the Python environment.

   ```powershell
   py -3.12 -m venv .venv
   .\.venv\Scripts\python.exe -m pip install capstone==5.0.9 unicorn==2.1.4 lz4==4.4.5
   ```

2. In the MSYS2 UCRT64 shell, install the native build dependencies.

   ```sh
   pacman -S --needed make curl mingw-w64-ucrt-x86_64-clang mingw-w64-ucrt-x86_64-lld \
     mingw-w64-ucrt-x86_64-SDL3 mingw-w64-ucrt-x86_64-ffmpeg \
     mingw-w64-ucrt-x86_64-vulkan-devel mingw-w64-ucrt-x86_64-shaderc
   ```

3. Place your own base game export at `extracted/exefs/` and `extracted/romfs/` under the repository root. The checked title ID is `0100C2601A33E000`, with main build ID prefix `B82C110629D23785`. ExeFS should contain `main`, `main.npdm`, `rtld`, `sdk`, and `subsdk0`.

4. From the repository root in the UCRT64 shell, generate, build, and run.

   ```sh
   make gen
   make -j4 RELEASE=1 build/armsrecomp.exe build/armsgame.dll
   LARECOMP_DATA_ROOT="$(cygpath -am extracted)" \
     LARECOMP_GAME_LIB="$(cygpath -am build/armsgame.dll)" \
     ./build/armsrecomp.exe "$(cygpath -am extracted)"
   ```

   The executable still uses the inherited `armsrecomp.exe` name. The current session log is available through `build/armsrecomp.log`. The generated C, game DLL, and original game files belong in your local checkout.

## Credits

The Windows runtime and recompiler are based on [ARMS Rearmed](https://github.com/VirtuaQuest/Arms-Rearmed) and [LAS Recomp](https://github.com/peiikai/LASRecomp). See `LICENSE.LASRecomp` and the license files alongside the vendored components in `third_party/`. The build fetches pinned AMD FidelityFX dependencies separately.

## 中文说明

这是《蔷薇与椿》的 Windows 原生静态重编译预览版。请将自己的 Switch 本体导出放进 `extracted/exefs/` 和 `extracted/romfs/`，按上文指令在本机构建。Windows 已实测进入剧情首战并胜利。虚拟左右 Joy-Con 已分别验证，覆盖挥动命中和闪避教学。实体蓝牙 Joy-Con 和后续关卡仍待实测。
