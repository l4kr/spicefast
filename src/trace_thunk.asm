EXTERN trace_record:PROC
PUBLIC trace_orig
PUBLIC trace_thunk_table

SLOTS EQU 48
ARGS EQU 12

_TEXT SEGMENT

trace_common PROC FRAME
    push rbx
    .pushreg rbx
    sub rsp, 0F0h
    .allocstack 0F0h
    .endprolog
    mov ebx, eax
    mov [rsp+0C0h], rcx
    mov [rsp+0C8h], rdx
    mov [rsp+0D0h], r8
    mov [rsp+0D8h], r9
    movdqa [rsp+80h], xmm0
    movdqa [rsp+90h], xmm1
    movdqa [rsp+0A0h], xmm2
    movdqa [rsp+0B0h], xmm3
    mov ecx, ebx
    call trace_record
    i = 0
    REPT ARGS
        mov rax, [rsp+120h+i*8]
        mov [rsp+20h+i*8], rax
        i = i + 1
    ENDM
    mov rcx, [rsp+0C0h]
    mov rdx, [rsp+0C8h]
    mov r8, [rsp+0D0h]
    mov r9, [rsp+0D8h]
    movdqa xmm0, [rsp+80h]
    movdqa xmm1, [rsp+90h]
    movdqa xmm2, [rsp+0A0h]
    movdqa xmm3, [rsp+0B0h]
    lea rax, trace_orig
    call QWORD PTR [rax+rbx*8]
    mov [rsp+0C0h], rax
    movdqa [rsp+80h], xmm0
    lea ecx, [rbx+SLOTS]
    call trace_record
    mov rax, [rsp+0C0h]
    movdqa xmm0, [rsp+80h]
    add rsp, 0F0h
    pop rbx
    ret
trace_common ENDP

ENTRY MACRO n
trace_entry_&n& PROC
    mov eax, n
    jmp trace_common
trace_entry_&n& ENDP
ENDM

n = 0
REPT SLOTS
    ENTRY %n
    n = n + 1
ENDM

_TEXT ENDS

_DATA SEGMENT
ALIGN 8
trace_orig QWORD SLOTS DUP (0)

ROW MACRO n
    QWORD trace_entry_&n&
ENDM

trace_thunk_table LABEL QWORD
n = 0
REPT SLOTS
    ROW %n
    n = n + 1
ENDM
_DATA ENDS

END
