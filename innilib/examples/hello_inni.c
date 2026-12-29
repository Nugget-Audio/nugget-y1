/***************************************************************************
 * hello_inni.c - Minimal Cross-Device InniLib Example (Y1, Y2 & Future)
 *
 * Demonstrates writing a single C binary that runs unmodified on Innioasis
 * Y1, Innioasis Y2, and future Nugget-supported players via inni_get_caps().
 ****************************************************************************/
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "innilib.h"

int main(void)
{
    if (inni_init() != 0) {
        fprintf(stderr, "inni_init() failed\n");
        return 1;
    }

    const struct inni_device_caps *caps = inni_get_caps();
    printf("Device:  %s (%s, SoC: %s)\n", caps->name, caps->id, caps->soc);
    printf("Backend: %s | Kernel: %s (%s)\n",
           inni_backend_name(),
           caps->kernel_release,
           inni_kernel_is_nugget() ? "Nugget 6.18" : "Legacy 3.4");
    printf("Display: %dx%d @ %d DPI | CPUs: %d\n",
           inni_fb_width(), inni_fb_height(), caps->fb_dpi, caps->cpu_cores);
    printf("Battery: %d%% (%d mV, charging=%d)\n",
           inni_battery_percent(), inni_battery_voltage_mv(),
           inni_battery_is_charging() ? 1 : 0);

    inni_shutdown();
    return 0;
}
