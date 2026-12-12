/******************************************************************************

	power_driver.c

******************************************************************************/

#include <stddef.h>
#include "power_driver.h"

const power_driver_t power_unsupported = {
	.ident = "unsupported",
};

bool power_has_capability(uint32_t capability)
{
	return power_driver != NULL &&
		(power_driver->capabilities & capability) == capability;
}

bool power_query_battery_status(power_battery_status_t *status)
{
	if (status == NULL)
		return false;

	status->percent = -1;
	status->charging = false;

	if (!power_has_capability(POWER_CAP_BATTERY) ||
		power_driver->queryBatteryStatus == NULL)
		return false;

	return power_driver->queryBatteryStatus(status);
}

int32_t power_query_cpu_clock_mhz(void)
{
	if (!power_has_capability(POWER_CAP_CPU_CLOCK) ||
		power_driver->queryCpuClockMHz == NULL)
		return 0;
	return power_driver->queryCpuClockMHz();
}

int32_t power_query_bus_clock_mhz(void)
{
	if (!power_has_capability(POWER_CAP_CPU_CLOCK) ||
		power_driver->queryBusClockMHz == NULL)
		return 0;
	return power_driver->queryBusClockMHz();
}

int32_t power_query_firmware_cpu_clock_mhz(void)
{
	if (!power_has_capability(POWER_CAP_CPU_CLOCK) ||
		power_driver->queryFirmwareCpuClockMHz == NULL)
		return 0;
	return power_driver->queryFirmwareCpuClockMHz();
}
