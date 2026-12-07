# Android ClassInjector for Rise / TDB71

适用于本项目的 Switch 16.0.1 ARM64 运行时。声明和 C++ 登记方式沿用 [ClassInjector for Rise / TDB71 PR #1](https://github.com/paean-of-guidance/mhwilds/pull/1)。[Calculator.cpp](examples/Calculator.cpp) 和 [calculator.toml](examples/calculator.toml) 取自该 PR，随附其 [MIT 许可证](examples/LICENSE.txt)。

## 构建与导入

需要 Python 3.11+、Android NDK 和包含 ClassInjector 的 MHRise APK。从仓库根目录执行下列命令。`ANDROID_NDK_HOME` 应指向 NDK 根目录，也可传入 `--ndk`。

```sh
python tools/classinjector/build_mod.py tools/classinjector/examples/calculator.toml tools/classinjector/examples/Calculator.cpp --lua tools/classinjector/examples/calculator_test.lua --output Calculator-Android.zip
```

在「MOD 与金手指」导入 ZIP 并启用，完全退出游戏后重新启动。进入存档，Lua 验收脚本会检查新类与 System.Object 的名称查询、实例身份、参数名和两次整数运算。成功时日志中会出现 `[ClassInjector] Calculator passed (42, -13)`。安装、停用或替换类型提供程序后均需冷启动。

## 声明自己的类型

从示例改写 TOML 的 `types.name`、方法名、返回类型、参数和带版本的 `binding`。在 C++ 的 `CI_REGISTER_FUNCTIONS` 中用同一名称、版本登记函数。实例方法在 ARM64 上依次接收 VM 上下文、实例指针和托管参数。工具把声明和实现编译进 ZIP 内的 `reframework/classinjector/*.so`。PC 声明中的 `plugin.dll` 只用于 PC 部署，Android 构建的实现来自命令行指定的 C++ 源文件。

当前支持直接继承 `System.Object` 的无字段普通类、无参构造函数、普通实例方法及重载。参数与返回值使用原 TDB 中已有的具体类型，须能匹配游戏已有的按值实例调用签名。字段、虚方法覆盖、自定义父类、数组类型声明、泛型类型声明、接口及 RSZ 持久化超出本版范围。

运行时在首次 VM 初始化前追加 TDB 记录，新类型沿用引擎的类型构建、对象分配和反射调用。未安装提供程序时沿用原有启动流程。启用的提供程序如有重名、哈希冲突或缺失方法绑定，注册阶段会报告错误。

## 独立检查

在仓库根目录用 NDK 的 ARM64 编译器构建检查程序。在 ARM64 Android 设备的可执行目录运行，传入自己的 `exefs/main` 和解压后的 `reframework` 目录。后者的父目录应为可写、可加载原生库的设备私有目录。

```sh
aarch64-linux-android30-clang++ -std=c++20 -O2 -static-libstdc++ -Iruntime/src runtime/src/loader/nso.cpp runtime/src/loader/class_injector.cpp tools/tests/class_injector_device.cpp -llog -ldl -o class_injector_device
./class_injector_device /path/to/exefs/main /path/to/Calculator/reframework
```

这项检查覆盖类型 ID、原版重定位、名称查找和 ARM64 反射调用桩。游戏内对象分配与 `GetType()` 身份由 ZIP 中的 Lua 脚本验收。
