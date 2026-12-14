/* Must be the first RAM section, so the host can find it without the ELF file */
SECTION_PROLOGUE(.ikg_identity_result, (NOLOAD),)
{
	KEEP(*(.ikg_identity_result))
} GROUP_NOLOAD_LINK_IN(RAMABLE_REGION, RAMABLE_REGION)

ASSERT(ADDR(.ikg_identity_result) == ORIGIN(RAMABLE_REGION),
       "IKG identity result must be at the start of RAM")
