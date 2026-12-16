/* Relocatable link of the shim and upstream objects into linux.o, like Kbuild's module.lds (see docs/drivers/linux-driver-compatibility.md). */
SECTIONS {
    .text.linux_init : {
        *(.init.text .exit.text)
    }
    .rodata.linux_initcalls : {
        __initcall0_start = .; KEEP(*(.initcallearly.init)) KEEP(*(.initcall0.init)) KEEP(*(.initcall0s.init))
        __initcall1_start = .; KEEP(*(.initcall1.init)) KEEP(*(.initcall1s.init))
        __initcall2_start = .; KEEP(*(.initcall2.init)) KEEP(*(.initcall2s.init))
        __initcall3_start = .; KEEP(*(.initcall3.init)) KEEP(*(.initcall3s.init))
        __initcall4_start = .; KEEP(*(.initcall4.init)) KEEP(*(.initcall4s.init))
        __initcall5_start = .; KEEP(*(.initcall5.init)) KEEP(*(.initcall5s.init)) KEEP(*(.initcallrootfs.init))
        __initcall6_start = .; KEEP(*(.initcall6.init)) KEEP(*(.initcall6s.init))
        __initcall7_start = .; KEEP(*(.initcall7.init)) KEEP(*(.initcall7s.init))
        __initcall_end = .;
        *(.init.rodata)
    }
    .data.linux_init : {
        *(.init.data .exit.data)
    }
    /DISCARD/ : {
        *(.text.drm_sched_job_add_syncobj_dependency)
        *(.modinfo .export_symbol .discard.* .exitcall.exit)
    }
}
