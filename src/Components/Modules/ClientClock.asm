EXTERN ClientClock_AdjustTimeDelta:PROC

.data

ClientClock_AdjustTimeDeltaReturn DQ 1400F52BDh

.code

; r11d is the server time of the new snapshot minus our time, edx the time
; between the last two snapshots, r8d the time delta of the client, r9d the time
; of the snapshot and ecx whether we came too close to it.
;
ClientClock_AdjustTimeDeltaStub PROC FRAME
  push        qword ptr [ClientClock_AdjustTimeDeltaReturn]
  sub         rsp, 48h
 .allocstack  48h
 .endprolog

  mov         dword ptr [rsp + 20h], ecx
  mov         dword ptr [rsp + 24h], edx
  mov         dword ptr [rsp + 28h], r8d
  mov         dword ptr [rsp + 2Ch], r9d
  mov         dword ptr [rsp + 30h], r11d

  mov         ecx, r11d
  call        ClientClock_AdjustTimeDelta

  mov         ecx, dword ptr [rsp + 20h]
  mov         edx, dword ptr [rsp + 24h]
  mov         r8d, dword ptr [rsp + 28h]
  mov         r9d, dword ptr [rsp + 2Ch]
  mov         r11d, dword ptr [rsp + 30h]
  add         rsp, 50h

  mov         esi, r8d

  test        al, al
  jz          game

  ; Where the game goes with its new time delta. esi is the old one.
  ;
  mov         rax, 1400F52BDh
  jmp         rax

game:
  mov         edi, r11d
  sub         edi, edx
  lea         r10d, [rdi - 10h]

  mov         rax, 1400F51C3h
  jmp         rax
ClientClock_AdjustTimeDeltaStub ENDP

END
