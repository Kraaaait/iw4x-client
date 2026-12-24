EXTERN Snapshots_SetClientRate:PROC

.code

; We are called from SV_UserinfoChanged() here, with the client in rbp.
;
Snapshots_SetClientRateStub PROC
  mov         rcx, rbp
  jmp         Snapshots_SetClientRate
Snapshots_SetClientRateStub ENDP

END
