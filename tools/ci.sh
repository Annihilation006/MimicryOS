#!/usr/bin/env bash
# MimicryOS test 分支迷你 CI
# 在装有 rustup + nasm + clang/gcc + qemu-system-x86_64 + mkbootimg 的
# Linux 上运行：  bash tools/ci.sh
# 流水线：宿主单测 → 内核构建 → 打包镜像 → QEMU 启动 → 屏幕点亮检查
set -u
cd "$(dirname "$0")/.."
export PATH="$HOME/.cargo/bin:$PATH"
MKBOOTIMG="${MKBOOTIMG:-$HOME/bootboot-master/mkbootimg/mkbootimg}"
SHOT=/tmp/mimicry_ci_shot.ppm
FAIL=0

echo "== MimicryOS test 分支 CI =="

echo "-- [1/5] 宿主单测 --"
if rustc --edition 2021 --test tools/test_root.rs -o /tmp/mim_test 2>&1 | grep -E '^error' ; then
    FAIL=1
fi
if [ "$FAIL" -eq 0 ]; then
    /tmp/mim_test >/tmp/mim_test.log 2>&1 || FAIL=1
    tail -3 /tmp/mim_test.log
    grep -E 'test result' /tmp/mim_test.log | tail -1
fi

if [ "$FAIL" -eq 0 ]; then
    echo "-- [2/5] 内核混合构建 (C+asm+Rust) --"
    # 支持在非 x86_64 主机（如 aarch64）上通过环境变量指定交叉工具链；
    # x86_64 上不设置时行为与原来完全相同。
    make ${CC:+CC="$CC"} ${LD:+LD="$LD"} ${OBJCOPY:+OBJCOPY="$OBJCOPY"} \
        >/tmp/mim_make.log 2>&1 || FAIL=1
    tail -2 /tmp/mim_make.log
    [ -f kernel.elf ] || FAIL=1
fi

if [ "$FAIL" -eq 0 ]; then
    echo "-- [3/5] 打包启动镜像 --"
    mkdir -p boot/sys
    cp kernel.elf boot/kernel.elf
    printf 'kernel=kernel.elf\n' > boot/sys/config
    "$MKBOOTIMG" iso_build/myos.json iso_build/myos.img >/tmp/mim_img.log 2>&1 || FAIL=1
    tail -1 /tmp/mim_img.log
fi

if [ "$FAIL" -eq 0 ]; then
    echo "-- [4/5] QEMU 无头启动 --"
    rm -f "$SHOT"
    ( sleep 15; echo "screendump $SHOT"; sleep 2; echo quit ) | \
        timeout 40 qemu-system-x86_64 -hda iso_build/myos.img -m 1024M \
        -display none -monitor stdio >/dev/null 2>&1
    [ -f "$SHOT" ] || { echo "!! 未捕获到屏幕截图"; FAIL=1; }
fi

if [ "$FAIL" -eq 0 ]; then
    echo "-- [5/5] 屏幕点亮检查 --"
    python3 - "$SHOT" <<'PYEOF' || FAIL=1
import sys
d = open(sys.argv[1], 'rb').read()
p = d.split(b'\n', 3)
w, h = map(int, p[1].split())
raw = p[3]
bright = 0
for y in range(min(300, h)):
    row = raw[y * w * 3:(y + 1) * w * 3]
    for x in range(w):
        if row[3 * x] + row[3 * x + 1] + row[3 * x + 2] > 180:
            bright += 1
print('前 300 行亮像素数:', bright)
sys.exit(0 if bright > 300 else 1)
PYEOF
fi

if [ "$FAIL" -eq 0 ]; then
    echo "-- [extra] Ring3 用户载荷绘制检查 --"
    python3 - "$SHOT" <<'PYEOF' || FAIL=1
import sys
d = open(sys.argv[1], 'rb').read()
p = d.split(b'\n', 3)
w, h = map(int, p[1].split())
raw = p[3]
n = 0
for y in range(155, 185):
    for x in range(27, 126):
        i = (y * w + x) * 3
        if raw[i] + raw[i+1] + raw[i+2] > 200:
            n += 1
print('RING3 文本区亮像素:', n)
# 引导器文字会造成假阳性, 真载荷文本 >450 (实测 558), 引导残留 ~370
sys.exit(0 if n > 450 else 1)
PYEOF
fi

if [ "$FAIL" -eq 0 ]; then
    echo "-- [extra] MFS Ring3 闭环检查 (行21) --"
    python3 - "$SHOT" <<'PYEOF' || FAIL=1
import sys
d = open(sys.argv[1], 'rb').read()
p = d.split(b'\n', 3)
w, h = map(int, p[1].split())
raw = p[3]
n = 0
for y in range(359, 368):
    for x in range(0, 300):
        i = (y * w + x) * 3
        if raw[i] + raw[i+1] + raw[i+2] > 180:
            n += 1
print('MFS 行21 亮像素:', n)
sys.exit(0 if n > 150 else 1)
PYEOF
fi

if [ "$FAIL" -eq 0 ]; then
    echo "-- [extra] init Ring3 心跳检查 (行23) --"
    python3 - "$SHOT" <<'PYEOF' || FAIL=1
import sys
d = open(sys.argv[1], 'rb').read()
p = d.split(b'\n', 3)
w, h = map(int, p[1].split())
raw = p[3]
n = 0
for y in range(391, 408):
    for x in range(0, 60):
        i = (y * w + x) * 3
        if raw[i] + raw[i+1] + raw[i+2] > 180:
            n += 1
print('init 行23 亮像素:', n)
# fd6→行23, 4 字符 INIT 约 128 亮像素; 无输出时接近 0
sys.exit(0 if n > 60 else 1)
PYEOF
fi

rm -rf boot
echo
if [ "$FAIL" -eq 0 ]; then
    echo "✅ CI PASS"
else
    echo "❌ CI FAIL"
fi
exit "$FAIL"
