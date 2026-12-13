// Copyright 2026 NVIDIA CORPORATION
// SPDX-License-Identifier: Apache-2.0

package engine

import (
	"fmt"
	"io/fs"
	"os"
	"path/filepath"
	"sort"
	"strconv"
	"strings"

	"sigs.k8s.io/yaml"

	"github.com/NVIDIA/k8s-test-infra/pkg/gpu/mocknvml/configs"
)

// pciDevicesRoot is where the kernel lists PCI functions. A variable so tests
// can point it at a staged tree.
var pciDevicesRoot = "/sys/bus/pci/devices"

// driverModuleVersionPath is where the kernel publishes the version of the
// loaded NVIDIA driver. A variable so tests can point it at a staged file.
var driverModuleVersionPath = "/sys/module/nvidia/version"

const pciVendorNVIDIA = 0x10de

// pciGPU is an NVIDIA display-class function found on the PCI bus.
type pciGPU struct {
	busID    string
	deviceID uint16
}

// pciDriverNVIDIA is the name the NVIDIA kernel driver binds devices under.
const pciDriverNVIDIA = "nvidia"

// discoverPCIGPUs lists the NVIDIA GPUs on the PCI bus that the NVIDIA driver
// has bound, in enumeration order, which is the order the driver probes them
// in and so the order of their minors. unbound counts the ones it has not: a
// GPU the driver refused, or one there is no driver for, is not a GPU NVML
// can report.
func discoverPCIGPUs() (gpus []pciGPU, unbound int) {
	entries, err := os.ReadDir(pciDevicesRoot)
	if err != nil {
		return nil, 0
	}

	for _, entry := range entries {
		dir := filepath.Join(pciDevicesRoot, entry.Name())
		vendor, ok := readSysfsHex(filepath.Join(dir, "vendor"))
		if !ok || vendor != pciVendorNVIDIA {
			continue
		}
		// Base class 0x03 is a display controller: VGA (0x0300) on
		// workstation boards, 3D (0x0302) on data centre ones.
		class, ok := readSysfsHex(filepath.Join(dir, "class"))
		if !ok || class>>16 != 0x03 {
			continue
		}
		device, ok := readSysfsHex(filepath.Join(dir, "device"))
		if !ok {
			continue
		}
		driver, err := os.Readlink(filepath.Join(dir, "driver"))
		if err != nil || filepath.Base(driver) != pciDriverNVIDIA {
			unbound++
			continue
		}
		gpus = append(gpus, pciGPU{busID: strings.ToUpper(entry.Name()), deviceID: uint16(device)})
	}
	sort.Slice(gpus, func(i, j int) bool { return gpus[i].busID < gpus[j].busID })
	return gpus, unbound
}

// pciGPUsLackDriver reports GPUs on the PCI bus with none of them bound to the
// NVIDIA driver, which is the state NVML answers "driver not loaded" in.
func pciGPUsLackDriver() bool {
	gpus, unbound := discoverPCIGPUs()
	return len(gpus) == 0 && unbound > 0
}

func readSysfsHex(path string) (uint64, bool) {
	data, err := os.ReadFile(path)
	if err != nil {
		return 0, false
	}
	value, err := strconv.ParseUint(strings.TrimPrefix(strings.TrimSpace(string(data)), "0x"), 16, 32)
	return value, err == nil
}

// embeddedProfileFor returns the built-in profile whose GPUs carry deviceID.
func embeddedProfileFor(deviceID uint16) (*YAMLConfig, error) {
	names, err := fs.Glob(configs.Profiles, "mock-nvml-config-*.yaml")
	if err != nil {
		return nil, err
	}
	for _, name := range names {
		// A MIG table is a sibling of a profile, not a profile.
		if strings.HasSuffix(name, ".mig.yaml") {
			continue
		}
		data, err := configs.Profiles.ReadFile(name)
		if err != nil {
			return nil, err
		}
		var config YAMLConfig
		if err := yaml.Unmarshal(data, &config); err != nil {
			return nil, fmt.Errorf("parsing built-in profile %s: %w", name, err)
		}
		pci := config.DeviceDefaults.PCI
		if pci != nil && uint16(pci.DeviceID>>16) == deviceID {
			return &config, nil
		}
	}
	return nil, fmt.Errorf("no built-in profile for PCI device %04x", deviceID)
}

// pciDiscoveredConfig builds a config from the GPUs on the PCI bus: the
// built-in profile of their model, with one device per function at that
// function's address.
//
// This is what serves a guest VM that was handed GPUs by passthrough. There
// the model and the addresses are decided by whoever assigned the devices,
// after anything that could have written a config for them, and the same
// library is loaded by the guest's own tooling and by every container, which
// share the PCI bus but no config path.
func pciDiscoveredConfig() (*YAMLConfig, error) {
	gpus, _ := discoverPCIGPUs()
	if len(gpus) == 0 {
		return nil, nil
	}
	gpus = gpus[:min(len(gpus), MaxDevices)]

	// A VM is given GPUs of one model, so the first one names the profile.
	config, err := embeddedProfileFor(gpus[0].deviceID)
	if err != nil {
		return nil, err
	}

	declared := make(map[int]DeviceOverride, len(config.Devices))
	for _, dev := range config.Devices {
		declared[dev.Index] = dev
	}
	devices := make([]DeviceOverride, 0, len(gpus))
	for i, gpu := range gpus {
		dev, ok := declared[i]
		if !ok {
			dev = DeviceOverride{Index: i, UUID: fmt.Sprintf("GPU-4d4f434b-0000-0000-0000-%012d", i)}
		}
		pci := PCIConfig{}
		if dev.PCI != nil {
			pci = *dev.PCI
		}
		pci.BusID = gpu.busID
		dev.PCI = &pci
		minor := i
		dev.MinorNumber = &minor
		devices = append(devices, dev)
	}
	config.Devices = devices
	config.System.NumDevices = len(devices)

	// The profile says which driver its model was captured on. Here a driver
	// is loaded and says which one it is, and tools hold the library to that:
	// nvidia-ctk looks the driver's libraries up by the version NVML reports.
	if version, err := os.ReadFile(driverModuleVersionPath); err == nil {
		if v := strings.TrimSpace(string(version)); v != "" {
			config.System.DriverVersion = v
		}
	}
	moveSwitchesOffGPUs(config, gpus)

	if err := validateYAMLConfig(config); err != nil {
		return nil, fmt.Errorf("validating built-in profile: %w", err)
	}
	return config, nil
}

// moveSwitchesOffGPUs gives a new address to each NVLink switch whose declared
// one now belongs to a discovered GPU.
//
// A profile lays its switches out around the addresses it gave its own GPUs.
// The addresses found on the bus were chosen without regard to that layout, so
// they can land on a switch, and two functions on one address is a config the
// engine refuses. The switches matter as NVLink remote endpoints, not for
// where they sit, so the one that is in the way moves: to a PCI segment of its
// own, which no real bus enumerates.
func moveSwitchesOffGPUs(config *YAMLConfig, gpus []pciGPU) {
	if config.NVLink == nil {
		return
	}
	taken := make(map[string]bool, len(gpus))
	for _, gpu := range gpus {
		taken[strings.ToLower(gpu.busID)] = true
	}
	for i := range config.NVLink.Switches {
		sw := &config.NVLink.Switches[i]
		if taken[strings.ToLower(sw.BDF)] {
			sw.BDF = fmt.Sprintf("ffff:%02x:00.0", i)
		}
	}
}
