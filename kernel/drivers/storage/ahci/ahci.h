/* kernel/drivers/storage/ahci/ahci.h — AHCI (SATA) host controller driver. */
#pragma once

/* Resets every AHCI controller and registers each SATA disk as a block device. */
void ahci_initialize(void);
