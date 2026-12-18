#ifndef COLIBRI_RUNTIME_SLOTS_H
#define COLIBRI_RUNTIME_SLOTS_H

#include <stdbool.h>
#include <stdint.h>
#include <colibri-sdk/colibri-io.h>
#define MAX_SLOTS 8

struct device;   /* Zephyr device handle, forward-declared for the EEPROM API */

/* What slot enumeration found in a slot's EEPROM. */
typedef enum
{
    SLOT_EMPTY = 0,     /* nothing answered (no module, or a blank EEPROM read as 0) */
    SLOT_INVALID,       /* an EEPROM without the factory fingerprint */
    SLOT_MODULE,        /* a programmed module */
} slot_state_t;

/* COLIBRI_DESCRIPTOR_MAX: the longest module descriptor read from an EEPROM
 * (colibri-sdk/module-descriptor.md); a longer one is ignored. */
#define COLIBRI_DESCRIPTOR_MAX 3072

typedef struct
{
    slot_state_t state;
    uint32_t serial_number;
    uint32_t vendor_id;
    uint32_t vendor_model_id;
    char* vendor_name;
    char* model_name;
    uint32_t revision;
    char* doc_link;
    char* product_link;
    char* descriptor;           /* the module descriptor (JSON, NUL-terminated), or NULL */
    uint32_t descriptor_len;
    uint8_t calibration_data[128];
    uint8_t driver_ram[256] __attribute__((aligned(8)));    // Dedicated RAM for this slot's static variables (.data/.bss)
    const Driver_Interface_t* vmt;                          // Pointer to the driver's functions (returned by register)
} slot_info_t;

int slots_initialize();
int slots_reinit_one(uint8_t slot);
void slots_tick(uint8_t slot, int64_t now);
void slots_event_for(uint8_t slot, event_t event, int64_t value);

/* What enumeration found in a slot (slot < MAX_SLOTS), or NULL. Read only;
 * slots_reinit_one() changes it. */
const slot_info_t* slot_get_info(uint8_t slot);

/*
 * Borrow/return a slot's EEPROM device under the shared bus lock. acquire()
 * blocks until the I/O thread is between ticks, selects the slot and returns
 * its EEPROM device (NULL if the slot is invalid or not ready). Always pair a
 * non-NULL acquire() with release().
 */
const struct device* slot_acquire_eeprom(uint8_t slot);
void slot_release(void);

int slot_set_power_state(uint8_t slot, bool enabled);
int slot_set_reset_state(uint8_t slot, bool asserted);

void slot_count_initialize();
int slot_count();

int slot_selected();

/* Defined in src/slots/i2c.c */
int slot_i2c_write(uint8_t address, uint8_t *data, uint16_t length);
int slot_i2c_read(uint8_t address, uint8_t *data, uint16_t length);

/* Defined in src/slots/spi.c */
int slot_spi_write(uint8_t address, uint8_t *data, uint16_t length);
int slot_spi_read(uint8_t address, uint8_t *to_write, uint8_t *to_read, uint16_t length);
/* Clock and SPI mode (0-3) for the selected slot's later transfers. */
int slot_spi_configure(uint32_t frequency, uint8_t mode);

extern const Host_API_t host_api;


#endif
