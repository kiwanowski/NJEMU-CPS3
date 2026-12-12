#include <psppower.h>
#include <systemctrl.h>
#include "common/power_driver.h"

static bool psp_queryBatteryStatus(power_battery_status_t *status) {
	status->percent = scePowerGetBatteryLifePercent();
	status->charging = scePowerIsBatteryCharging() != 0;
	return true;
}

/* The clock is left to the custom firmware; it is only read for logs. */
static int32_t psp_queryCpuClockMHz(void) {
	return scePowerGetCpuClockFrequencyInt();
}

static int32_t psp_queryBusClockMHz(void) {
	return scePowerGetBusClockFrequencyInt();
}

/* ARK's sctrlHENGetSpeed() reports its overclock (past 333 MHz), which
   scePower does not see; elsewhere the call may be missing (an error) */
static int32_t psp_queryFirmwareCpuClockMHz(void) {
	int32_t mhz = (int32_t)sctrlHENGetSpeed();
	return mhz > 0 && mhz < 1000 ? mhz : 0;
}

const power_driver_t power_psp = {
	.ident = "psp",
	.capabilities = POWER_CAP_BATTERY | POWER_CAP_CPU_CLOCK,
	.queryBatteryStatus = psp_queryBatteryStatus,
	.queryCpuClockMHz = psp_queryCpuClockMHz,
	.queryBusClockMHz = psp_queryBusClockMHz,
	.queryFirmwareCpuClockMHz = psp_queryFirmwareCpuClockMHz,
};
