#include <zephyr/linker/iterable_sections.h>

ITERABLE_SECTION_ROM(hio_atci, Z_LINK_ITERABLE_SUBALIGN)
ITERABLE_SECTION_ROM(hio_atci_cmd, Z_LINK_ITERABLE_SUBALIGN)
ITERABLE_SECTION_ROM(hio_atci_disable_listener, Z_LINK_ITERABLE_SUBALIGN)
