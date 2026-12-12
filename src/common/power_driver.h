/******************************************************************************

	power_driver.h

******************************************************************************/

#ifndef POWER_DRIVER_H
#define POWER_DRIVER_H

#include <stdint.h>
#include <stdbool.h>

/* The emulator never changes the CPU clock: on the PSP the custom firmware
 * sets it. The driver only reports it, for diagnostics. */
enum
{
	POWER_CAP_BATTERY = 1u << 0,
	POWER_CAP_CPU_CLOCK = 1u << 1,
};

typedef struct power_battery_status
{
	int32_t percent;
	bool charging;
} power_battery_status_t;

typedef struct power_driver
{
	/* Human-readable identifier. */
	const char *ident;
	uint32_t capabilities;
	bool (*queryBatteryStatus)(power_battery_status_t *status);
	/* current CPU clock in MHz */
	int32_t (*queryCpuClockMHz)(void);
	/* current memory bus clock in MHz (optional) */
	int32_t (*queryBusClockMHz)(void);
	/* the CPU clock the custom firmware set, which may be past what the
	   system reports (ARK's overclock); optional, 0 when unknown */
	int32_t (*queryFirmwareCpuClockMHz)(void);

} power_driver_t;

extern const power_driver_t power_unsupported;
extern const power_driver_t *const power_driver;

bool power_has_capability(uint32_t capability);
bool power_query_battery_status(power_battery_status_t *status);
/* current CPU clock in MHz, 0 when the platform cannot report it */
int32_t power_query_cpu_clock_mhz(void);
/* current memory bus clock in MHz, 0 when the platform cannot report it */
int32_t power_query_bus_clock_mhz(void);
/* the CPU clock the custom firmware set, 0 when unknown */
int32_t power_query_firmware_cpu_clock_mhz(void);

#endif /* POWER_DRIVER_H */
