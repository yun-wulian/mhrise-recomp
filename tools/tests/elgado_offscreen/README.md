# 埃尔加德港口深度预通道回归

使用游戏自己的 NVN 提交、附件和着色器，在 Android 的离屏窗口渲染港口道具店外场景。目标为每帧首个 1280×720、单采样的 D24S8 深度预通道。APK、游戏、存档、图像、原始日志和翻译所得的着色器由运行者在私有目录提供。

## 从源码构建

在仓库根目录运行。需 Python 3.9+、CMake 3.22+、Ninja、含 shader-tools 和 SPIRV-Tools 源码的 Android NDK（历史使用 r28c），以及本仓库 runtime 的常规构建依赖。PowerShell 示例中的环境变量分别指向本机 NDK 和 Ninja 可执行文件。

```powershell
$test = 'tools/tests/elgado_offscreen'
$out = 'build/elgado-test'
cmake -S $test -B $out -G Ninja "-DCMAKE_MAKE_PROGRAM=$env:NINJA" "-DCMAKE_TOOLCHAIN_FILE=$env:ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake" -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-30 -DANDROID_STL=c++_static -DCMAKE_BUILD_TYPE=Release -DELGADO_MODE=survey
cmake --build $out --target nnsdk nier offscreen
python "$test/run.py" run --help
```

将构建目录中的 `libnnsdk.so`、`libnier.so`、`offscreen` 交给设备 runner。用自己的兼容 APK、Turnip 驱动和已到达港口的存档运行 survey；进港后 `survey.arm` 触发短采集，取回 `hot-source.spv`。如改变模式后需保留旧库，先将其复制到本次运行的私有目录。切换模式可以复用此 Ninja 树。

```powershell
cmake -S $test -B $out -DELGADO_MODE=packed "-DELGADO_SHADER=$env:ELGADO_SHADER"
cmake --build $out --target nnsdk
```

| ELGADO_MODE | 测量 |
|---|---|
| survey | 记录真实 draw 和 UBO 序列，并导出目标着色器 |
| strict | 同帧比较，要求动态偏移一致，可测到零合批成本 |
| raw | 同帧比较按对象映射的原始缓冲区变体 |
| packed | 同帧比较 112 字节紧排 UBO 变体 |
| packed-live | 同一实际附件交替执行原始或紧排路径，每个选中帧仅画一次 |

raw、packed、packed-live 依赖从本场景获取的认证译码结果。生成器只在构建树内反汇编、重写、组装和验证。历史输入 SHA256 为 `b49341ba478c743a32f061b161d5781b5c30c372c5c414e2d201e64e1530be17`。

以下命令使用刚构建的 packed 库。设备 runner 会在主机输出根目录和设备测试目录中分别创建新的运行目录。填入实际 APK、驱动、设备序列号和数据位置；`--save`、`--profile` 接受主机目录或 `device:/绝对路径`。若 APK 中已有兼容 loader，可省略 `--loader`。通过现场截图确认场景后再开始采样。

```powershell
python "$test/run.py" run --mode packed --adb $env:ADB --serial $env:SERIAL --apk $env:APK --loader "$out/libnier.so" --nnsdk "$out/libnnsdk.so" --runner "$out/offscreen" --driver $env:TURNIP --save $env:SAVE --profile $env:PROFILE_DIR --exefs $env:DEVICE_EXEFS --romfs $env:DEVICE_ROMFS --output $env:CAPTURE_DIR --samples 65 --every 10
```

## 执行器版本与历史参照

注入器支持 Git 提交 `1cf5c6722a5666bf044a48bc88b84003809e11b7` 的逐阶段绑定路径，以及含 draw plan 的工作树路径。两者都在图形 set 0 的实际 Vulkan 绑定处读取本次 set、动态偏移、缓冲区句柄和范围。survey 给每次实际的 `push_buffer` 关联当前反射资源 `r`，按写入顺序记录资源类型、binding、常量缓冲槽及偏移。HEAD 的 `r` 来自 shader 的逐阶段资源遍历；工作树的 `r` 来自 plan 的对应槽。两者用 draw 本身的 `writes_storage` 判断写入。不同库的运行时间由各自独立采集。

历史统计使用当时的工作树渲染器，参考 APK SHA256 为 `16a7ce8a02f7318a8c47c51aea31e61db74d17c81894ed8f5ca4dde6cb07028b`，其原始 `libnnsdk.so` 为 `9664f7f46ee4118122a6a21fdb3708f6609fabfa34a9f4183b08bf869de9897a`。最终历史同帧实验库 SHA256 为 `9e5283469fbafcbc888ad75366ecc1fea3d72ae9f1ebb56872e37240403c706d`。库摘要用于识别输入，重新构建的测试依赖自己的逐像素校验。

## 采集与验证

三路模式进港后以 `stage.arm` 开始，`DEPTH_AB_PASS=0` 指定首个目标 pass。历史 packed-2 使用 `DEPTH_AB_PAIRS=65`、`DEPTH_AB_EVERY=10`。真实附件照常输出，参考和候选在同一初始深度及模板输入的副本上交替按 AB/BA 重放；每帧检验三组两两差异。建立 `save-oracle` 可保存下个采样帧的三个逐像素文件，均为小端 uint32，低 24 位深度、高 8 位模板。每个文件应为 3,686,400 字节。

单臂模式使用 `DEPTH_LIVE_SAMPLES=100`、`DEPTH_LIVE_EVERY=5`、`DEPTH_LIVE_WARM=4`。A 直接提交，B 在原附件上延迟收集并紧排、重放；CPU 由 NvnSubmit 线程时钟测量，GPU 由队列时间戳测量。报告会校验完整 ABBA 块、回退状态、绘制和批次数。进港前不建立 arm 文件，在独立运行中执行像素和单臂采集。

```powershell
python "$test/report.py" log $env:PAIRED_LOG --mode packed --samples 65 --oracle-dir $env:ORACLE_DIR
python "$test/report.py" log $env:LIVE_LOG --mode packed-live --samples 100
python "$test/report.py" history
python "$test/test_report.py"
```

`history/` 仅保存 Adreno 840、Turnip 1.4.368 的逐样本计数与计时。报告在历史 CSV 校验摘要后重新计算统计；运行新日志时同样检查采样完整性、目标 pass 和像素。配对计时跳过前两帧，按相邻 AB/BA 块计算平均差；单臂按热身后的四帧 ABBA 块计算平均差。输出是这些块的中位数和 95% 块重采样区间。正差表示 B 较慢。

历史 packed-2 的 65 帧均通过 D24 和 S8 三向逐像素比较，每帧合并调用数中位数为 311，GPU 配对差为 +0.1095 ms。单臂 100 帧、24 个热 ABBA 块，提交线程差 +1.2429 ms，GPU 差 +0.1206 ms。这些数值仅对应这一道预通道；新驱动、新设备的计时可直接与历史比较，正确性由实际采集结果判定。
