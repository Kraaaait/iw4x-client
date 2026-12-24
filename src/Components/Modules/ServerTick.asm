EXTERN ServerTick_SVFrame:PROC
EXTERN ServerTick_IsArchived:PROC
EXTERN ServerTick_SkipKillcamSnapshot:PROC

.data

ServerTick_SVFrameReturn         DQ 14023AB8Dh
ServerTick_ArchiveSnapshotReturn DQ 1402407F3h
ServerTick_StoreArchiveReturn    DQ 140240934h
ServerTick_KillcamReturn         DQ 140240226h

.code

; We are after the wait in SV_Frame() here. This replaces the rest of the
; function, up to its epilogue.
;
ServerTick_SVFrameStub PROC FRAME
  push        qword ptr [ServerTick_SVFrameReturn]
  sub         rsp, 28h
 .allocstack  28h
 .endprolog

  call        ServerTick_SVFrame
  add         rsp, 30h

  mov         rax, 14023AB8Dh
  jmp         rax
ServerTick_SVFrameStub ENDP

; ecx is the state of the server, which the code we skip to still needs.
;
ServerTick_ArchiveSnapshotStub PROC FRAME
  push        qword ptr [ServerTick_ArchiveSnapshotReturn]
  sub         rsp, 48h
 .allocstack  48h
 .endprolog

  cmp         ecx, 2
  jne         skip

  mov         qword ptr [rsp + 20h], r9
  mov         qword ptr [rsp + 28h], r10
  mov         qword ptr [rsp + 30h], r11

  call        ServerTick_IsArchived

  mov         r9, qword ptr [rsp + 20h]
  mov         r10, qword ptr [rsp + 28h]
  mov         r11, qword ptr [rsp + 30h]
  mov         ecx, 2

  test        al, al
  jz          skip

  add         rsp, 50h
  mov         rax, 1402407CAh
  jmp         rax

skip:
  add         rsp, 50h
  mov         rax, 1402407F3h
  jmp         rax
ServerTick_ArchiveSnapshotStub ENDP

; Again, ecx is the state of the server. The game has just compared it to 2, but
; making room on the stack changes the flags.
;
ServerTick_StoreArchiveStub PROC FRAME
  push        qword ptr [ServerTick_StoreArchiveReturn]
  sub         rsp, 28h
 .allocstack  28h
 .endprolog

  cmp         ecx, 2
  jne         skip

  call        ServerTick_IsArchived
  test        al, al
  jz          skip

  add         rsp, 30h
  mov         rax, 14024082Ch
  jmp         rax

skip:
  add         rsp, 30h
  mov         rax, 140240934h
  jmp         rax
ServerTick_StoreArchiveStub ENDP

; ecx is the state of the client, esi its number and rbx the client itself.
;
ServerTick_KillcamSnapshotStub PROC FRAME
  push        qword ptr [ServerTick_KillcamReturn]
  sub         rsp, 48h
 .allocstack  48h
 .endprolog

  mov         qword ptr [rsp + 20h], rcx
  mov         qword ptr [rsp + 28h], r9
  mov         qword ptr [rsp + 30h], r10

  mov         ecx, esi
  call        ServerTick_SkipKillcamSnapshot

  mov         rcx, qword ptr [rsp + 20h]
  mov         r9, qword ptr [rsp + 28h]
  mov         r10, qword ptr [rsp + 30h]
  add         rsp, 50h

  test        al, al
  jnz         skip

  lea         eax, [rcx - 1]
  mov         dword ptr [rbx + 14h], 0

  mov         rdx, 140240205h
  jmp         rdx

skip:
  mov         rax, 140240226h
  jmp         rax
ServerTick_KillcamSnapshotStub ENDP

END
