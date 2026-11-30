// init 的 Ring3 引导程序（规范 I1/I2/I5 + init §4/§5）
// 最小闭环：等待 svcmgr(NASM) 回送 READY(48B, op=1)，结果写 fd6（行23）。
//
// 位置无关：字符串在栈上构造，不依赖 .bss，也不依赖 .rodata 字面量
// （平坦二进制装载后 .rodata 的引用在本内核环境下不可靠）。
//
// 接收缓冲按规范 §10 用 SYS_BRK 申请：内核在用户态上下文执行 syscall 时
// 借用用户栈，放栈上的缓冲会被内核栈帧覆盖。放在 BRK 分配的独立内存里
// 既符合规范，也避开这个问题。
//
// READY 等待按规范 §5.3 用超时+轮询实现（睡眠间隔 100ms，上限 30 秒）：
// 规范允许"所有等待都必须有超时"。

#![no_std]
#![no_main]

use core::arch::asm;

const SYS_WRITE: u64 = 1;
const SYS_IPC_RECV_NB: u64 = 29;
const SYS_BRK: u64 = 15;
const SYS_SPAWN: u64 = 11;
const SYS_SLEEP: u64 = 14;
const SYS_YIELD: u64 = 12;
const SYS_CAP_GET: u64 = 27;

const READY_TIMEOUT_TICKS: u32 = 300; // 30 秒 / 100ms
// BRK 缓冲布局: [0..48]=消息体 [48..56]=len [56..60]=cap
const BRK_SIZE: u64 = 64;

#[panic_handler]
fn panic(_: &core::panic::PanicInfo) -> ! {
    loop {
        unsafe { asm!("int 0x80", in("rax") SYS_YIELD, lateout("rax") _) }
    }
}

#[inline(always)]
fn cap_get(role: u64) -> u64 {
    let ret: u64;
    unsafe { asm!("int 0x80", in("rax") SYS_CAP_GET, in("rdi") role, lateout("rax") ret) }
    ret
}

#[inline(always)]
fn brk(want: u64) -> u64 {
    let ret: u64;
    unsafe { asm!("int 0x80", in("rax") SYS_BRK, in("rsi") want, lateout("rax") ret) }
    ret
}

#[inline(always)]
fn spawn(tok: u64, name: *const u8, arg: *const u8, arglen: u64) -> u64 {
    let ret: u64;
    unsafe {
        asm!(
            "int 0x80",
            in("rax") SYS_SPAWN, in("rdi") tok, in("rsi") name,
            in("rdx") arg, in("r8") arglen, lateout("rax") ret,
        );
    }
    ret
}

#[inline(always)]
fn ipc_recv_nb(tok: u64, buf: *mut u8, len_out: *mut u64, cap_out: *mut u32) -> u64 {
    let ret: u64;
    unsafe {
        asm!(
            "int 0x80",
            in("rax") SYS_IPC_RECV_NB, in("rdi") tok, in("rsi") buf,
            in("rdx") len_out, in("r8") cap_out, lateout("rax") ret,
        );
    }
    ret
}

#[inline(always)]
fn puts(fd: u64, s: &[u8]) {
    unsafe {
        asm!(
            "int 0x80",
            in("rax") SYS_WRITE, in("rdi") fd,
            in("rsi") s.as_ptr(), in("rdx") s.len(),
            lateout("rax") _,
        );
    }
}

#[inline(always)]
fn sleep(ticks: u64) {
    unsafe { asm!("int 0x80", in("rax") SYS_SLEEP, in("rsi") ticks, lateout("rax") _) }
}

/// 在栈上构造 7 字节字符串（文件名 "svcmgr\0"）
fn stack_str7(bytes: &[u8]) -> [u8; 7] {
    let mut out = [0u8; 7];
    unsafe {
        let dst = out.as_mut_ptr();
        let src = bytes.as_ptr();
        let mut i = 0usize;
        while i < 7 {
            if i < bytes.len() {
                core::ptr::write(dst.add(i), core::ptr::read(src.add(i)));
            }
            i = i.wrapping_add(1);
        }
    }
    out
}

/// 在栈上构造 6 字节字符串（避免依赖 .rodata 字面量）。
/// 用裸指针逐字节拷贝, 避免数组索引与泛型比较触发 panic 桩。
fn stack_str6(bytes: &[u8]) -> [u8; 6] {
    let mut out = [0u8; 6];
    unsafe {
        let dst = out.as_mut_ptr();
        let src = bytes.as_ptr();
        let mut i = 0usize;
        while i < 6 {
            if i < bytes.len() {
                core::ptr::write(dst.add(i), core::ptr::read(src.add(i)));
            }
            i = i.wrapping_add(1);
        }
    }
    out
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    let tok_ep = cap_get(4);
    let tok_spawn = cap_get(3);

    // 规范 init §4: 引导表按顺序启动, 第 2 项为 svcmgr。
    // 文件名在栈上构造 (.rodata 字面量在本内核装载后不可用)。
    let name = stack_str7(b"svcmgr");
    let empty = [0u8; 1];
    let slot = spawn(tok_spawn, name.as_ptr(), empty.as_ptr(), 0);

    // 规范 §10: 缓冲区来自 SYS_BRK
    let region = brk(BRK_SIZE);
    if region == 0 || region == u64::MAX {
        // 申请失败也要报告并保活（规范 §9.1）
        let msg: [u8; 6] = stack_str6(b"NO BRK");
        puts(6, &msg);
        loop {
            sleep(100);
        }
    }

    let buf = region as *mut u8;
    let len_ptr = region.wrapping_add(48) as *mut u64;
    let cap_ptr = region.wrapping_add(56) as *mut u32;

    // 等 READY（48 字节, op=1），带超时（规范 §5.3）
    let mut got = false;
    let mut waited = 0u32;
    let mut msg_len = 0u64;
    let mut first = 0u8;
    while waited < READY_TIMEOUT_TICKS {
        unsafe {
            core::ptr::write(len_ptr, 0u64);
            core::ptr::write(cap_ptr, 0u32);
        }
        let r = ipc_recv_nb(tok_ep, buf, len_ptr, cap_ptr);
        if r == 0 {
            msg_len = unsafe { core::ptr::read(len_ptr) };
            first = unsafe { core::ptr::read(buf) };
            got = true;
            break;
        }
        sleep(10); // 100ms
        waited = waited.wrapping_add(1);
    }

    // 长度先校验再使用（规范 §9.5）；op=1 为 READY
    let ok = got && msg_len >= 4 && first == 1;
    let msg: [u8; 6] = if ok {
        stack_str6(b"SVC OK")
    } else {
        stack_str6(b"SVC ER")
    };
    puts(6, &msg);

    // init 不退出（规范 §9.1）：持续保活
    loop {
        sleep(100);
    }
}
