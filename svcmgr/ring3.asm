; svcmgr/ring3.asm — 服务管理器 Ring3 引导组件（NASM Intel 语法）
; init 规范引导表第 2 项。启动后向 init 的端点发 READY（48 字节, op=1）。
BITS 64

%define SYS_IPC_SEND 4
%define SYS_SLEEP   14
%define SYS_EXIT    60
%define SYS_CAP_GET 27
%define ROLE_READY_EP 4

start:
    ; 端点令牌经能力系统取 (角色 4 = init 的 READY 端点)
    mov eax, SYS_CAP_GET
    mov edi, ROLE_READY_EP
    int 0x80
    cmp rax, -1
    je .fail
    test eax, eax
    jz .fail
    mov r12d, eax

    ; 栈上构造 48 字节 READY 消息并清零
    sub rsp, 64
    mov rdi, rsp
    mov ecx, 6
    xor eax, eax
    rep stosq
    mov dword [rsp], 1       ; op = READY
    mov dword [rsp + 4], 1   ; tag

    ; SYS_IPC_SEND(ep, buf, 48)
    mov eax, SYS_IPC_SEND
    mov edi, r12d
    mov rsi, rsp
    mov edx, 48
    int 0x80
    test rax, rax
    jnz .fail

    ; 服务循环：让出 CPU 等待后续请求（规范：不退出、不死循环）
.loop:
    mov eax, SYS_SLEEP
    xor rdi, rdi
    mov rsi, 100
    int 0x80
    jmp .loop

.fail:
    mov eax, SYS_EXIT
    int 0x80
