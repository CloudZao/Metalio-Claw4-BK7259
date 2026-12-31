[中文](../开发规范.md) | English

# BK7259 xingzhi-ai-395

Application project for the Xiaozhi AI voice-chat development board (BK7259, 3.95-inch NV3051F 720x720 MIPI display + GT911 touch + NT26 4G). It uses LVGL v9 on the Beken Armino SMP SDK. The application layer is maintained separately, and the SDK is not included in this repository.

- Remote repository: `git@gitee.com:shenzhen-yunzao-network/bk7259-ai-395.git`
- Project path: `~/bk7259-ai-395`
- Product manual: [Product and Hardware](product-and-hardware.md), [Software and Apps](software-and-apps.md), [Build and Flash](build-and-flash.md)

## 1. How the Project Relates to the SDK

The project contains application code only. When building, use `SDK_DIR` to point to the local SDK:

```bash
cd ~/bk7259-ai-395
make bk7259 SDK_DIR=/home/xbox/bk_avdk_smp
```

- `Makefile`: `SDK_DIR ?= $(abspath ../..)`; `SDK_DIR=` on the command line overrides the default. The entry point is `$(SDK_DIR)/tools/build_tools/build_files/project_main.mk`.
- `CMakeLists.txt`: `include($ENV{ARMINO_TOOLS_PATH}/build_tools/cmake/project.cmake)`; the toolchain comes from the SDK.
- The project can be located anywhere, and the SDK is not copied.

### 1.1 What Goes in the Project and What Must Change in the SDK

Can go in the project:

- Everything under `ap/`: `ap_main.c`, `modem_cli.c`, panel, touch, `Kconfig`, `defconfig` and `usr_gpio_cfg.h`; also `partitions/` and `cp/`.
- To customize an SDK component, copy the whole component to `ap/components/<same name>`. `EXTRA_COMPONENTS_DIRS` in `CMakeLists.txt` makes the project copy override the SDK one. The current `ap/components/bk_modem` is a customized copy for NT26 4G.

Must be changed in the SDK (not in this repository):

- Shared code such as `bk_avdk_smp/ap/components/...`, `middleware/`, `driver/`, `lvgl` and `wifi/lwip`.
- Toolchain, build scripts and linker scripts.

Rule: if `EXTRA_COMPONENTS_DIRS` can override it, keep it in the project. Modify the SDK only when shared code has to change.

### 1.2 Updating the SDK Patch

Changes to shared SDK code are kept as a patch in `patches/bk_avdk_smp-v4.0.1.13.patch`. See [Build and Flash](build-and-flash.md#sdk-patch) for how to apply it. The patch contains only the changes this project needs. After changing the SDK, regenerate the patch and commit it together with the project changes:

```bash
cd ~/bk7259-ai-395
git -C /home/xbox/bk_avdk_smp diff --full-index --binary release/v4.0.1.13 > patches/bk_avdk_smp-v4.0.1.13.patch
```

- The command above exports **all** changes in the SDK directory. If the SDK is shared with other projects, start from a clean `release/v4.0.1.13`, apply this patch, add the new changes, and generate the patch from there.
- `git diff` does not include newly created files. If the SDK has new files, first run `git add -N <file>` in the SDK directory.
- When moving to another SDK version, also update the patch file name, the tag in the command and the baseline version in the documentation.
- `patches/.gitattributes` keeps LF line endings in the patch. Do not delete it.

## 2. Building and Flashing

```bash
cd ~/bk7259-ai-395
make bk7259 SDK_DIR=/home/xbox/bk_avdk_smp
# Firmware: build/bk7259/bk7259-ai-395/package/all-app.bin
```

- If only `.c` files changed, an incremental `make bk7259` is enough.
- If you change a Kconfig symbol that **already exists** in `defconfig`, delete the generated directories first; otherwise the old `sdkconfig` takes precedence:

  ```bash
  rm -rf build/bk7259/bk7259-ai-395/bk7259_ap/config
  rm -rf build/bk7259/bk7259-ai-395/bk7259/config
  ```

- Ninja already builds in parallel. The machine has only 2 cores, so a slow full build is normal.
- For flashing, SD card assets, CLI and FAQ, see [Build and Flash](build-and-flash.md).

## 3. Commit Rules

- Commit project source only. Do not commit `build/`, logs or `out/`.
- If an SDK-related change must be kept in the repository, prefer an `ap/components/<same name>` override. If shared code in `bk_avdk_smp` must change, update the patch in `patches/` (see 1.2).

## 4. Clear the Old Configuration After Config Changes

```bash
rm -rf build/bk7259/bk7259-ai-395/{bk7259_ap,bk7259}/config
```

## 5. Camera Preview

```text
ap_cmd camera preview on
```
