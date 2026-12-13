// Copyright 2026 NVIDIA CORPORATION
// SPDX-License-Identifier: Apache-2.0

package engine

import (
	"os"
	"path/filepath"
	"strconv"
	"strings"
)

// pciDevicesRoot is where the kernel lists PCI functions. A variable so tests
// can point it at a staged tree.
var pciDevicesRoot = "/sys/bus/pci/devices"

// pciDriverNVIDIA is the name the NVIDIA kernel driver binds devices under.
const pciDriverNVIDIA = "nvidia"

// countPCIGPUs counts the NVIDIA display-class functions on the PCI bus, and
// how many of them the NVIDIA driver has bound. In a guest that was handed
// GPUs by passthrough this is the only description of them there is. Only a
// bound GPU is one CUDA can use, which also keeps the device count in step
// with what the NVML mock reports from the same source.
func countPCIGPUs() (bound, present int) {
	entries, err := os.ReadDir(pciDevicesRoot)
	if err != nil {
		return 0, 0
	}

	for _, entry := range entries {
		dir := filepath.Join(pciDevicesRoot, entry.Name())
		if vendor, ok := readSysfsHex(filepath.Join(dir, "vendor")); !ok || vendor != 0x10de {
			continue
		}
		if class, ok := readSysfsHex(filepath.Join(dir, "class")); !ok || class>>16 != 0x03 {
			continue
		}
		present++
		if driver, err := os.Readlink(filepath.Join(dir, "driver")); err == nil && filepath.Base(driver) == pciDriverNVIDIA {
			bound++
		}
	}
	return bound, present
}

func readSysfsHex(path string) (uint64, bool) {
	raw, err := os.ReadFile(path)
	if err != nil {
		return 0, false
	}
	value, err := strconv.ParseUint(strings.TrimPrefix(strings.TrimSpace(string(raw)), "0x"), 16, 64)
	return value, err == nil
}
