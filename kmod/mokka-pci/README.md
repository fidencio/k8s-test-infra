# mokka_pci

A host kernel module that puts simulated NVIDIA GPUs on the PCI bus, behind a
mock IOMMU and bound to a VFIO driver, so that they can be passed to a virtual
machine the way real GPUs are. It touches no real hardware: its devices live
in a PCI domain of their own, `ff00`.

Load it only on a node you can afford to lose, such as a CI runner or a
throwaway VM. A bug in a kernel module takes the node down with it.

## Requirements

- Linux 7.0 or later, on x86_64 or arm64. That is the oldest kernel the module
  was built and run on.
- A kernel with `CONFIG_PCI`, `CONFIG_IOMMU_API`, `CONFIG_IOMMUFD` and
  `CONFIG_VFIO_PCI_CORE`.
- The headers of the kernel the node runs, and DKMS.

## Install with DKMS

DKMS rebuilds the module for every kernel the node boots into, so a kernel
update does not leave the node without it.

From a release tarball:

```bash
sudo tar -xzf mokka-pci-<version>.dkms.tar.gz -C /usr/src
sudo dkms install mokka-pci/<version>
```

From a checkout:

```bash
sudo make -C kmod/mokka-pci dkms-install
```

`make -C kmod/mokka-pci dkms-tarball` builds the tarball. The version is the
Mokka release the sources belong to; pass `VERSION=` to set another.

DKMS skips a kernel the module cannot be built for, one that is too old or
lacks an option above, and reports it in `dkms status`. It does not fail the
installation of that kernel.

On a node with Secure Boot, DKMS signs the module with its own key, and that
key has to be enrolled before the kernel accepts the module. Your
distribution's DKMS documentation says how.

To remove it:

```bash
sudo make -C kmod/mokka-pci dkms-uninstall
```

or `sudo dkms remove mokka-pci/<version> --all`, and delete
`/usr/src/mokka-pci-<version>`.

## Load

The devices are given as a list of PCI device IDs, one per slot:

```bash
sudo modprobe mokka_pci gpus=2330,2330
lspci -D -n -d 10de:
```

To load it at boot with the same devices:

```bash
echo 'options mokka_pci gpus=2330,2330' | sudo tee /etc/modprobe.d/mokka-pci.conf
echo mokka_pci | sudo tee /etc/modules-load.d/mokka-pci.conf
```

## Unload

The devices have to be unplugged first, which fails while a virtual machine
still holds one:

```bash
echo 1 | sudo tee /sys/module/mokka_pci/parameters/unplug
sudo rmmod mokka_pci
```

Installing a new version with DKMS does not replace a module that is loaded.
Unload it and load it again to run the new one.

## Build without DKMS

```bash
make -C kmod/mokka-pci
sudo insmod kmod/mokka-pci/mokka_pci.ko gpus=2330
```
