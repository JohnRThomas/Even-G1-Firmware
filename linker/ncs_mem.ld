/*
 * Retained block shared with the bootloader and the network core
 * (struct ncs_mem, src/main.h), fixed at the top 1 KiB of sram0_shared.
 */
.ncs_mem 0x2007fc00 (NOLOAD) :
{
	KEEP(*(.ncs_mem))
}

/*
 * The application's RAM ends at CONFIG_SRAM_BASE_ADDRESS + CONFIG_SRAM_SIZE KiB (0x20070000):
 * above it is the memory shared with the network core (sram0_shared: the IPC buffers and the
 * block above), which the linker's RAM region reaches into. What is left between the image's
 * end and that address is the C library's heap (malloc(): the state allocated at start-up, the
 * LC3 encoder while the microphone runs, the touch controller's firmware update), so the image
 * must leave G1_LIBC_HEAP_MIN of it.
 */
G1_LIBC_HEAP_MIN = 0x8000;
ASSERT(_end + G1_LIBC_HEAP_MIN <= CONFIG_SRAM_BASE_ADDRESS + CONFIG_SRAM_SIZE * 1024,
       "RAM: the image leaves less than G1_LIBC_HEAP_MIN below the network core's shared memory")
