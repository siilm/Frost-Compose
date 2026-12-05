/* RIP-local veneers copied into the proxy's RX page. All sites enter with aligned RSP. */
.intel_syntax noprefix
.text
.macro begin name
.global r2_\name, r2_\name\()_end, r2_\name\()_slots
r2_\name:
.endm
.macro slots name, count
r2_\name\()_slots:
.rept \count
    .quad 0
.endr
r2_\name\()_end:
.endm
.macro save
    push rax
    push rcx
    push rdx
    push r8
    push r9
    push r10
    push r11
    sub rsp, 0x88
    movaps [rsp+0x20],xmm0
    movaps [rsp+0x30],xmm1
    movaps [rsp+0x40],xmm2
    movaps [rsp+0x50],xmm3
    movaps [rsp+0x60],xmm4
    movaps [rsp+0x70],xmm5
.endm
.macro restore
    movaps xmm0,[rsp+0x20]
    movaps xmm1,[rsp+0x30]
    movaps xmm2,[rsp+0x40]
    movaps xmm3,[rsp+0x50]
    movaps xmm4,[rsp+0x60]
    movaps xmm5,[rsp+0x70]
    add rsp,0x88
    pop r11
    pop r10
    pop r9
    pop r8
    pop rdx
    pop rcx
    pop rax
.endm

begin promote
    mov r8,r13
    call [rip+r2_promote_slots]
    test al,al
    jnz 1f
    jmp [rip+r2_promote_slots+8]
1:  jmp [rip+r2_promote_slots+16]
slots promote,3

begin wait_crew
    save
    lea rcx,[rbp-0x10]
    mov edx,[rsp+0xc0+0x54]
    call [rip+r2_wait_crew_slots]
    test al,al
    jnz 1f
    restore
    mov rdx,[rip+r2_wait_crew_slots+8]
    mov edx,[rdx]
    jmp [rip+r2_wait_crew_slots+16]
1:  restore
    jmp [rip+r2_wait_crew_slots+24]
slots wait_crew,4

begin takeover
    save
    movzx ecx,dil
    mov edx,r14d
    call [rip+r2_takeover_slots]
    restore
    call [rip+r2_takeover_slots+8]
    jmp [rip+r2_takeover_slots+16]
slots takeover,3

begin unstick
    save
    mov rcx,rsi
    mov edx,[rbp-0x74]
    movaps xmm2,xmm15
    movaps xmm3,xmm10
    call [rip+r2_unstick_slots]
    movd xmm15,eax
    shr rax,32
    movd xmm10,eax
    restore
    ucomiss xmm15,xmm3
    jp 1f
    jz 2f
1:  jmp [rip+r2_unstick_slots+8]
2:  jmp [rip+r2_unstick_slots+16]
slots unstick,3

begin spawn
    save
    lea rcx,[rbp+0x430]
    lea rdx,[rbp+0x30]
    mov r8d,r9d
    mov r9d,esi
    call [rip+r2_spawn_slots]
    mov esi,eax
    restore
    test esi,esi
    js 1f
    jmp [rip+r2_spawn_slots+8]
1:  jmp [rip+r2_spawn_slots+16]
slots spawn,3

begin repush
    mov r8,rsi
    mov r9d,[rbp-0x50]
    call [rip+r2_repush_slots]
    jmp [rip+r2_repush_slots+8]
slots repush,2
