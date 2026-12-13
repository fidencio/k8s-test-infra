// Copyright 2026 NVIDIA CORPORATION
// SPDX-License-Identifier: Apache-2.0

package engine

import (
	"fmt"
	"os"
	"path/filepath"
	"testing"

	"github.com/stretchr/testify/require"
)

// The tests in this package must not see the GPUs of the machine they run
// on; the ones about discovery stage a PCI tree of their own.
func init() {
	pciDevicesRoot = "/nonexistent"
}

// stagePCIGPUs points discovery at a PCI tree holding one GPU per address.
func stagePCIGPUs(t *testing.T, driver string, deviceID uint16, addresses ...string) {
	t.Helper()
	root := t.TempDir()
	for _, address := range addresses {
		dir := filepath.Join(root, address)
		require.NoError(t, os.Mkdir(dir, 0o755))
		for name, value := range map[string]string{
			"vendor": "0x10de",
			"device": fmt.Sprintf("0x%04x", deviceID),
			"class":  "0x030200",
		} {
			require.NoError(t, os.WriteFile(filepath.Join(dir, name), []byte(value+"\n"), 0o644))
		}
		// The link only has to name the driver; it need not resolve.
		require.NoError(t, os.Symlink("../../bus/pci/drivers/"+driver, filepath.Join(dir, "driver")))
	}
	previous := pciDevicesRoot
	pciDevicesRoot = root
	t.Cleanup(func() { pciDevicesRoot = previous })
}

// Every built-in profile has to come up at the addresses a VM gives its GPUs,
// including the ones its own NVLink switches were declared at.
func TestPCIDiscoveredConfigEveryProfile(t *testing.T) {
	models := map[uint16]string{
		0x1eb8: "NVIDIA T4",
		0x20b0: "NVIDIA A100-SXM4-40GB",
		0x2330: "NVIDIA H100 80GB HBM3",
		0x26b9: "NVIDIA L40S",
		0x2901: "NVIDIA B200",
		0x2941: "NVIDIA GB200",
		0x31c2: "NVIDIA GB300 NVL",
	}
	for deviceID, name := range models {
		t.Run(name, func(t *testing.T) {
			stagePCIGPUs(t, "nvidia", deviceID, "0000:01:00.0", "0000:02:00.0", "0000:03:00.0", "0000:04:00.0")

			config, err := pciDiscoveredConfig()
			require.NoError(t, err)
			require.NotNil(t, config)
			require.Equal(t, name, config.DeviceDefaults.Name)
			require.Len(t, config.Devices, 4)
			require.Equal(t, "0000:03:00.0", config.Devices[2].PCI.BusID)
		})
	}
}

func TestPCIDiscoveredConfigNoGPUs(t *testing.T) {
	stagePCIGPUs(t, "nvidia", 0x2330)

	config, err := pciDiscoveredConfig()
	require.NoError(t, err)
	require.Nil(t, config)
}

// The loaded driver's version wins over the one the profile was captured on.
func TestPCIDiscoveredConfigTakesLoadedDriverVersion(t *testing.T) {
	stagePCIGPUs(t, "nvidia", 0x2330, "0000:01:00.0")

	config, err := pciDiscoveredConfig()
	require.NoError(t, err)
	require.Equal(t, "580.65.06", config.System.DriverVersion)

	versionFile := filepath.Join(t.TempDir(), "version")
	require.NoError(t, os.WriteFile(versionFile, []byte("615.71.09\n"), 0o644))
	previous := driverModuleVersionPath
	driverModuleVersionPath = versionFile
	t.Cleanup(func() { driverModuleVersionPath = previous })

	config, err = pciDiscoveredConfig()
	require.NoError(t, err)
	require.Equal(t, "615.71.09", config.System.DriverVersion)
}

// A GPU another driver holds is not one NVML reports.
func TestPCIDiscoveredConfigNeedsNVIDIADriver(t *testing.T) {
	stagePCIGPUs(t, "vfio-pci", 0x2330, "0000:01:00.0")

	config, err := pciDiscoveredConfig()
	require.NoError(t, err)
	require.Nil(t, config)
	require.True(t, pciGPUsLackDriver())
}

// Existing installs describe their GPUs in a config file, and that has to
// keep winning on a node that happens to have GPUs on the PCI bus as well.
func TestLoadConfigPrefersConfigFileOverPCI(t *testing.T) {
	stagePCIGPUs(t, "nvidia", 0x2330, "0000:01:00.0", "0000:02:00.0", "0000:03:00.0", "0000:04:00.0")

	configPath := filepath.Join(t.TempDir(), "config.yaml")
	yamlContent := `version: "1.0"
system:
  driver_version: "550.163.01"
  num_devices: 2
device_defaults:
  name: "Tesla T4"
`
	require.NoError(t, os.WriteFile(configPath, []byte(yamlContent), 0o644))

	ClearConfigCache()
	t.Cleanup(ClearConfigCache)
	t.Setenv("MOCK_NVML_CONFIG", configPath)

	config := LoadConfig()
	require.Equal(t, 2, config.NumDevices)
	require.Equal(t, "550.163.01", config.DriverVersion)
	require.NotNil(t, config.YAMLConfig)
	require.Equal(t, "Tesla T4", config.YAMLConfig.DeviceDefaults.Name)
}

func TestLoadConfigUsesPCIWithoutConfigFile(t *testing.T) {
	stagePCIGPUs(t, "nvidia", 0x2330, "0000:01:00.0", "0000:02:00.0", "0000:03:00.0", "0000:04:00.0")

	ClearConfigCache()
	t.Cleanup(ClearConfigCache)
	t.Setenv("MOCK_NVML_CONFIG", "")
	require.Empty(t, resolveConfigPath(), "this machine has a mock NVML config installed")

	config := LoadConfig()
	require.Equal(t, 4, config.NumDevices)
	require.NotNil(t, config.YAMLConfig)
	require.Equal(t, "NVIDIA H100 80GB HBM3", config.YAMLConfig.DeviceDefaults.Name)
}
