// init 的 Ring3 薄壳：把状态机与真实 syscall 接起来。
// 产物为位置无关平坦二进制，装到 0x400000，不依赖 .bss。
// 当前实现最小闭环：周期性向 init 控制台行(fd6)打印心跳，
// 证明 init 已由内核拉起并持续运行（规范 I1）。
// 后续接入 state.rs 的 READY/TICK/SPAWN 事件。

#![no_std]
#![no_main]

use core::arch::asm;

const SYS_WRITE: u64 = 1;
const SYS_SLEEP: u64 = 14;
const SYS_YIELD: u64 = 12;

#[panic_handler]
fn panic(_: &core::panic::PanicInfo) -> ! {
    loop {
        unsafe { asm!("int 0x80", in("rax") SYS_YIELD, lateout("rax") _) };
    }
}

fn sleep(ticks: u64) {
    unsafe {
        asm!("int 0x80", in("rax") SYS_SLEEP, in("rsi") ticks, lateout("rax") _);
    }
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    // 位置无关：字符串在栈上构造，避免编译器生成绝对地址引用
    // （规范 §10 要求平坦二进制位置无关）。
    let msg = [b'I', b'N', b'I', b'T'];
    loop {
        unsafe {
            asm!(
                "int 0x80",
                in("rax") SYS_WRITE,
                in("rdi") 6u64,
                in("rsi") msg.as_ptr(),
                in("rdx") msg.len(),
                lateout("rax") _,
            );
        }
        sleep(100);
    }
}
