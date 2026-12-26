.syntax unified
.fpu vfpv3-d16
.text
.align 2
.arm
.global probe_arm
.global probe_arm_end
.type probe_arm,%function
probe_arm:
    vmov s0, r0
    vmov s1, r1
    vdiv.f32 s0, s0, s1
    vmov r0, s0
    bx lr
probe_arm_end:
.size probe_arm, .-probe_arm

.align 2
.thumb
.thumb_func
.global probe_thumb
.global probe_thumb_end
.type probe_thumb,%function
probe_thumb:
    vmov s0, r0
    vmov s1, r1
    vdiv.f32 s0, s0, s1
    vmov r0, s0
    bx lr
probe_thumb_end:
.size probe_thumb, .-probe_thumb

.section .note.GNU-stack,"",%progbits
