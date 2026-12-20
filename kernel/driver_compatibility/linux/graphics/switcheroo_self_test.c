/* kernel/driver_compatibility/linux/graphics/switcheroo_self_test.c — boot self-test: Linux's vga_switcheroo binds two GPUs and the discrete GPU's audio function to a simulated ATPX/_DSM handler. */
#include <linux/pci.h>
#include <linux/vga_switcheroo.h>
#include "driver_compatibility/linux/internal.h"

/* What the simulated handler and clients saw. */
static struct {
    int initialized;
    int ddc_owner;
    int audio_bound_to;
} observed;

static struct pci_dev integrated_gpu, discrete_gpu, discrete_audio;

static int handler_initialize(void)
{
    observed.initialized++;
    return 0;
}

/* Like ATPX and nouveau's Optimus _DSM: the mux owner before the switch, or -errno. */
static int handler_switch_ddc(enum vga_switcheroo_client_id id)
{
    int previous = observed.ddc_owner;
    observed.ddc_owner = id;
    return previous;
}

static enum vga_switcheroo_client_id handler_client_id(struct pci_dev *pdev)
{
    return pdev == &integrated_gpu ? VGA_SWITCHEROO_IGD : VGA_SWITCHEROO_DIS;
}

static const struct vga_switcheroo_handler handler = {
    .init = handler_initialize, .switch_ddc = handler_switch_ddc, .get_client_id = handler_client_id,
};

static void audio_gpu_bound(struct pci_dev *pdev, enum vga_switcheroo_client_id id)
{
    (void)pdev;
    observed.audio_bound_to = id;
}

static const struct vga_switcheroo_client_ops gpu_operations = {};
static const struct vga_switcheroo_client_ops audio_operations = { .gpu_bound = audio_gpu_bound };

/* The handler arrives last, as amdgpu's ATPX handler or nouveau's _DSM handler does after both GPUs probed. */
static bool clients_register(void)
{
    return !vga_switcheroo_register_client(&integrated_gpu, &gpu_operations, false) &&
           !vga_switcheroo_register_audio_client(&discrete_audio, &audio_operations, &discrete_gpu) &&
           !vga_switcheroo_register_client(&discrete_gpu, &gpu_operations, false) && !observed.initialized &&
           !vga_switcheroo_register_handler(&handler, VGA_SWITCHEROO_CAN_SWITCH_DDC);
}

bool linux_compatibility_switcheroo_self_test(void)
{
    observed.ddc_owner = VGA_SWITCHEROO_IGD;
    observed.audio_bound_to = -1;
    bool passed = clients_register() && observed.initialized == 1 && observed.audio_bound_to == VGA_SWITCHEROO_DIS &&
                  vga_switcheroo_handler_flags() == VGA_SWITCHEROO_CAN_SWITCH_DDC &&
                  vga_switcheroo_get_client_state(&discrete_gpu) == VGA_SWITCHEROO_ON;
    int previous = vga_switcheroo_lock_ddc(&discrete_gpu);   // the inactive GPU reads the panel's EDID
    passed = passed && previous == VGA_SWITCHEROO_IGD && observed.ddc_owner == VGA_SWITCHEROO_DIS;
    vga_switcheroo_unlock_ddc(&discrete_gpu);
    passed = passed && observed.ddc_owner == VGA_SWITCHEROO_IGD;
    vga_switcheroo_unregister_client(&discrete_audio);
    vga_switcheroo_unregister_client(&discrete_gpu);
    vga_switcheroo_unregister_client(&integrated_gpu);
    vga_switcheroo_unregister_handler();
    return passed && vga_switcheroo_get_client_state(&discrete_gpu) == VGA_SWITCHEROO_NOT_FOUND;
}
