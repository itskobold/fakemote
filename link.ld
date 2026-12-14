OUTPUT_FORMAT("elf32-bigarm")
OUTPUT_ARCH(arm)
ENTRY(_start)

/* Sections area */
MEMORY {
	table		: ORIGIN = 0x0, LENGTH = 0x4000
	exe(rx)		: ORIGIN = 0x13970000, LENGTH = 0xA000
	data(rw)	: ORIGIN = 0x1397A000, LENGTH = 0xD000
}

SECTIONS {
	.ios_info_table : {
		KEEP (*(.ios_info_table))
	} > table

	.init : {
		*(.init)
		. = ALIGN(4);
	} > exe

	/* Friivolution's build: the jumps OH1 is patched to (main.c) */
	.veneers : {
		KEEP(*(.veneers))
	} > exe

	.text : {
		*(.text*)
		*(.gnu.warning)
		*(.gnu.linkonce.t.*)
		*(.init)
		*(.glue_7)
		*(.glue_7t)
		. = ALIGN(4);
	} > exe

	.rodata : {
		*(.rodata)
		*all.rodata*(*)
		*(.roda)
		*(.rodata.*)
		*(.gnu.linkonce.r.*)
		. = ALIGN(4);
	} > exe

	.data : {
		*(.data*)
		*(.data.*)
		*(.gnu.linkonce.d.*)
		. = ALIGN(4);
	} > data

	.bss (NOLOAD) : {
		*(.dynsbss)
		*(.gnu.linkonce.sb.*)
		*(.bss*)
		*(COMMON)
		KEEP(*(.ios_bss))
		. = ALIGN(4);
	} > data
}
