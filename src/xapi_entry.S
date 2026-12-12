/* SPDX-License-Identifier: Apache-2.0 */
.text

/* These entry points preserve the public SysV arguments and return raw XAPI results. */
.macro export_call name, number, argc
    .global \name
    .type \name,@function
\name:
    .if \argc < 6
        xor %r9d, %r9d
    .endif
    .if \argc < 5
        xor %r8d, %r8d
    .endif
    .if \argc < 4
        xor %r10d, %r10d
    .else
        mov %rcx, %r10
    .endif
    .if \argc < 3
        xor %edx, %edx
    .endif
    .if \argc < 2
        xor %esi, %esi
    .endif
    .if \argc < 1
        xor %edi, %edi
    .endif
    .if \number > 0xffffffff
        movabs $\number, %rax
    .else
        mov $\number, %eax
    .endif
    syscall
    ret
    .size \name, . - \name
.endm

export_call xapi_Output,                 7381, 1
export_call xapi_Input,                  7382, 1
export_call xapi_Getch,                  7383, 0
export_call xapi_EndLine,                7384, 0
export_call xapi_PrintLine,              7385, 1
export_call xapi_OpenFile,               7387, 1
export_call xapi_CloseFile,              7388, 1
export_call xapi_Fork,                   7389, 0
export_call xapi_Execve,                 7390, 3
export_call xapi_GetSystemVersion,       7391, 1
export_call xapi_CreateWindow,           7392, 2
export_call xapi_SetWindowTitle,         7393, 2
export_call xapi_CloseWindow,            7394, 1
export_call xapi_SetIcon,                7395, 2
export_call xapi_DrawPoint,              7396, 4
export_call xapi_DrawLine,               7397, 6
export_call xapi_DrawText,               7402, 6
export_call xapi_DrawBMP,                7403, 6
export_call xapi_DrawPNG,                7404, 6
export_call SetMsgPrcor,                 7405, 2
export_call xapi_ReadBuffer,             7406, 6
export_call xapi_WriteBuffer,            7407, 6
export_call xapi_WriteBufferA,           7408, 6
export_call xapi_RefreshWindow,          7409, 1
export_call xapi_Button,                 7410, 5
export_call xapi_ButtonEmp,              7411, 5
export_call xapi_GetTime,                7412, 0
export_call xapi_GetCurrentUser,         7413, 1
export_call xapi_ReadBufferA,            7417, 6
export_call xapi_Getline,                7418, 1
export_call xapi_DrawPicture,            7419, 6
export_call xapi_CreateFile,             7420, 1
export_call xapi_DeleteFile,             7421, 1
export_call xapi_RenameFile,             7422, 2
export_call xapi_ReadFile,               7423, 4
export_call xapi_WriteFile,              7424, 4
export_call xapi_Mkdir,                  7425, 1
export_call xapi_GetWindowSize,          7426, 3
export_call xapi_OutputSerial,           7427, 1
export_call xapi_SendAppMessage,         7429, 2
export_call xapi_Sleep,                  7430, 1
export_call xapi_CalcTextWidth,          7431, 2
export_call xapi_DeleteButton,           7432, 2
export_call xapi_GetTimeX,               7433, 1
export_call xapi_GetCpuModel,            7434, 1
export_call xapi_GetMemorySize,          7435, 0
export_call xapi_RegisterRightButtonMenu,7436, 3
export_call xapi_DeleteRightButtonMenu,  7437, 1
export_call xapi_RefreshPartWindow,      7438, 5
export_call xapi_Run,                    7439, 1
export_call xapi_GetPicSize,              7440, 3
export_call xapi_MapMemory,              7443, 3
export_call xapi_Rmdir,                  7444, 1
export_call xapi_DrawSvg,                7446, 6
export_call xapi_DrawFA,                 7447, 6
export_call xapi_GetTaskList,            7448, 2
export_call xapi_KillProcess,            7449, 1
export_call xapi_FileDialog,             7450, 5
export_call xapi_RunArgs,                7451, 2
export_call xapi_UserOobeRequired,       7452, 0
export_call xapi_UserList,               7453, 2
export_call xapi_GetTextInputBox,        7457, 2
export_call xapi_DeleteTextInputBox,     7458, 1
export_call xapi_GetTimeNano,            7459, 0
export_call xapi_PutSwitch,              7460, 5
export_call xapi_SetSwitch,              7461, 3
export_call xapi_DeleteSwitch,           7462, 2
export_call xapi_SendNotification,       7465, 1
export_call xapi_SetNotifyPrcor,         7466, 1
export_call xapi_LoadPicture,            7463, 4
export_call xapi_PutVerticalScrollBar,   7467, 6
export_call xapi_PutHorizontalScrollBar, 7468, 6
export_call xapi_DeleteScrollBar,        7469, 2
export_call xapi_SetScrollBarPosition,   7470, 3
export_call xapi_SearchFile_freem,       7471, 2
export_call xapi_GetSystemStats,         7472, 1
export_call xapi_CaptureScreen,          7473, 4
export_call xapi_ImeSetContext,          7484, 1
export_call xapi_AnimationStart,         7487, 2
export_call xapi_AnimationControl,       7488, 2
export_call xapi_AnimationQuery,         7489, 2
export_call xapi_AnimationRelease,       7490, 1
export_call xapi_HighlightNotice,        7491, 2
export_call xapi_GetCurrentPermissions,  7497, 1
export_call xapi_SpawnInherited,         7499, 2
export_call xapi_QueryFileAccess,        7500, 2
export_call xapi_RequestFileAccess,      7501, 2
export_call xapi_RequestSpecialPermission, 7502, 1
export_call xapi_WindowControl,          7510, 3
export_call xapi_RunEnv,                 7520, 3
export_call xapi_GetEnvironment,         7521, 3
export_call xapi_DrawCheckbox,           7522, 1
export_call xapi_GetCheckbox,            7523, 1
export_call xapi_GetLanguage,             128956723895689214, 0

.macro audio_call name, op
    .global \name
    .type \name,@function
\name:
    mov %rcx, %r8
    mov %rdx, %r10
    mov %rsi, %rdx
    mov %rdi, %rsi
    mov $\op, %edi
    xor %r9d, %r9d
    mov $7495, %eax
    syscall
    ret
    .size \name, . - \name
.endm

audio_call xapi_AudioEnumDevices, 0
audio_call xapi_AudioGetDeviceInfo, 1
audio_call xapi_AudioOpen, 2
audio_call xapi_AudioWrite, 3
audio_call xapi_AudioRead, 4
audio_call xapi_AudioControl, 5
audio_call xapi_AudioQuery, 6
audio_call xapi_AudioWait, 7
audio_call xapi_AudioSetVolume, 8
audio_call xapi_AudioSetMute, 9
audio_call xapi_AudioClose, 10
audio_call xapi_AudioGetDeviceSettings, 11
audio_call xapi_AudioSetDeviceSettings, 12

.section .note.GNU-stack,"",@progbits
