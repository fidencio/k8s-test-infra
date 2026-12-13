// Copyright 2026 NVIDIA CORPORATION
// SPDX-License-Identifier: Apache-2.0

package engine

import (
	"os"
	"path/filepath"
	"testing"
)

// The tests in this package must not see the GPUs of the machine they run
// on; the ones about discovery stage a PCI tree of their own.
func init() {
	pciDevicesRoot = "/nonexistent"
}

// stagePCIDevice adds a PCI function to a staged tree, bound to driver unless
// that is empty.
func stagePCIDevice(t *testing.T, root, bdf, vendor, class, driver string) {
	t.Helper()
	dir := filepath.Join(root, bdf)
	if err := os.MkdirAll(dir, 0o755); err != nil {
		t.Fatal(err)
	}
	if driver != "" {
		// The link only has to name the driver; it need not resolve.
		if err := os.Symlink("../../bus/pci/drivers/"+driver, filepath.Join(dir, "driver")); err != nil {
			t.Fatal(err)
		}
	}
	for name, value := range map[string]string{"vendor": vendor, "class": class} {
		if err := os.WriteFile(filepath.Join(dir, name), []byte(value+"\n"), 0o644); err != nil {
			t.Fatal(err)
		}
	}
}

func TestDeviceCountFollowsPCIBus(t *testing.T) {
	root := t.TempDir()
	stagePCIDevice(t, root, "0000:00:01.0", "0x1af4", "0x010000", "virtio-pci")
	stagePCIDevice(t, root, "0000:03:00.0", "0x10de", "0x030200", "nvidia")
	stagePCIDevice(t, root, "0000:04:00.0", "0x10de", "0x030000", "nvidia")
	stagePCIDevice(t, root, "0000:05:00.0", "0x10de", "0x0c0330", "xhci_hcd")
	stagePCIDevice(t, root, "0000:06:00.0", "0x10de", "0x030200", "")

	saved := pciDevicesRoot
	pciDevicesRoot = root
	t.Cleanup(func() { pciDevicesRoot = saved })

	if got := NewEngine().deviceCount; got != 2 {
		t.Errorf("device count from PCI bus = %d, want 2", got)
	}

	t.Setenv("MOCK_CUDA_NUM_DEVICES", "5")
	if got := NewEngine().deviceCount; got != 5 {
		t.Errorf("device count with explicit override = %d, want 5", got)
	}
}

func TestDeviceCountDefaultsWithoutPCIGPUs(t *testing.T) {
	saved := pciDevicesRoot
	pciDevicesRoot = t.TempDir()
	t.Cleanup(func() { pciDevicesRoot = saved })

	if got := NewEngine().deviceCount; got != DefaultDeviceCount {
		t.Errorf("device count = %d, want default %d", got, DefaultDeviceCount)
	}
}

// A GPU the driver did not bind is not one CUDA can use, and the default
// count must not stand in for it.
func TestDeviceCountNeedsNVIDIADriver(t *testing.T) {
	root := t.TempDir()
	stagePCIDevice(t, root, "0000:03:00.0", "0x10de", "0x030200", "")
	stagePCIDevice(t, root, "0000:04:00.0", "0x10de", "0x030200", "vfio-pci")

	saved := pciDevicesRoot
	pciDevicesRoot = root
	t.Cleanup(func() { pciDevicesRoot = saved })

	if got := NewEngine().deviceCount; got != 0 {
		t.Errorf("device count with no GPU bound to the driver = %d, want 0", got)
	}
}
