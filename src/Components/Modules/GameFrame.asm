EXTERN GameFrame_GetTurretFireFrames:PROC
EXTERN GameFrame_GetVehicleFireFrames:PROC

.data

GameFrame_TurretFireReturn  DQ 140191FBCh
GameFrame_VehicleFireReturn DQ 14029FBB4h

.code

; rax is the weapon here, rbx the turret, rsi its user and rdi the state of the
; turret, which keeps the time until the next shot. The function that the game
; calls next takes the turret and its user.
;
GameFrame_TurretFireStub PROC FRAME
  push        qword ptr [GameFrame_TurretFireReturn]
  sub         rsp, 28h
 .allocstack  28h
 .endprolog

  mov         ecx, dword ptr [rax + 3Ch]
  call        GameFrame_GetTurretFireFrames

  mov         dword ptr [rdi + 8], eax
  mov         rcx, rbx
  mov         rdx, rsi
  add         rsp, 30h

  mov         rax, 140191FBCh
  jmp         rax
GameFrame_TurretFireStub ENDP

; rax is the weapon here too. The game puts the time until the next shot in ecx,
; and r11 is where it is about to restore its registers from.
;
GameFrame_VehicleFireStub PROC FRAME
  push        qword ptr [GameFrame_VehicleFireReturn]
  sub         rsp, 28h
 .allocstack  28h
 .endprolog

  mov         qword ptr [rsp + 20h], r11
  mov         ecx, dword ptr [rax + 3Ch]
  call        GameFrame_GetVehicleFireFrames

  mov         ecx, eax
  mov         r11, qword ptr [rsp + 20h]
  movaps      xmm7, xmmword ptr [r11 - 20h]
  add         rsp, 30h

  mov         rax, 14029FBB4h
  jmp         rax
GameFrame_VehicleFireStub ENDP

END
