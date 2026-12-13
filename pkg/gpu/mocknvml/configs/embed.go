// Copyright 2026 NVIDIA CORPORATION
// SPDX-License-Identifier: Apache-2.0

// Package configs carries the GPU profiles inside the library, for a process
// that has real-looking GPUs on its PCI bus but was given no config file.
package configs

import "embed"

// Profiles holds every profile document in this directory.
//
//go:embed mock-nvml-config-*.yaml
var Profiles embed.FS
