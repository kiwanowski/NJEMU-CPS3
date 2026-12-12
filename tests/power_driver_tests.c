#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "common/power_driver.h"

static bool test_query_battery(power_battery_status_t *status)
{
	status->percent = 42;
	status->charging = true;
	return true;
}

static int32_t test_query_cpu_clock(void)
{
	return 333;
}

static const power_driver_t test_power_driver = {
	.ident = "test",
	.capabilities = POWER_CAP_BATTERY | POWER_CAP_CPU_CLOCK,
	.queryBatteryStatus = test_query_battery,
	.queryCpuClockMHz = test_query_cpu_clock,
};

const power_driver_t *const power_driver = &test_power_driver;

static void test_capabilities(void)
{
	assert(power_has_capability(POWER_CAP_BATTERY));
	assert(power_has_capability(POWER_CAP_CPU_CLOCK));
	assert(power_has_capability(POWER_CAP_BATTERY | POWER_CAP_CPU_CLOCK));
	assert(!power_has_capability(1u << 7));
}

static void test_battery_status(void)
{
	power_battery_status_t status = {0};

	assert(!power_query_battery_status(NULL));
	assert(power_query_battery_status(&status));
	assert(status.percent == 42);
	assert(status.charging);
}

static void test_cpu_clock(void)
{
	assert(power_query_cpu_clock_mhz() == 333);
	/* the driver has no bus clock or firmware clock query */
	assert(power_query_bus_clock_mhz() == 0);
	assert(power_query_firmware_cpu_clock_mhz() == 0);
}

int main(void)
{
	test_capabilities();
	test_battery_status();
	test_cpu_clock();
	return 0;
}
