Tenstorrent Atlantis (``tt-atlantis``)
======================================

The Tenstorrent Atlantis platform is a collaboration between Tenstorrent
and CoreLab Technology. It is based on the Atlantis SoC, which includes
the Ascalon-X CPU and other IP from Tenstorrent and CoreLab Technology.

The Tenstorrent Ascalon-X is a high performance 64-bit RVA23 compliant
RISC-V CPU.

tt-atlantis QEMU model features
-------------------------------

* 8-core Ascalon-X CPU Cluster
* RV32 Real-time CPU (RCPU)
* RISC-V compliant Advanced Interrupt Architecture
* DW8250 compatible UART x5
* 4 PRCMs (Clock and Reset Controllers)

Boot options
------------

* ``x-rcpu`` enables the RCPU model to run alongside the Ascalon cluster and is
  disabled by default. When the RCPU is enabled, ``UART0``, the RCPU's console,
  will be mapped to the second -serial on the command line. TCG requires that
  all cores are included in the smp count. When the RCPU is enabled, the smp
  count is the number of Ascalon harts + 1. Since the default smp count is 8,
  when ``x-rcpu=on`` only 7 Ascalon cores are enabled. The user must specify
  ``-smp cpu=9`` in order to have 8 Ascalon cores.

* ``-smp cpus=`` The smp cpu field is the total number of harts in the system.
  By default, the smp count is the number of Ascalon harts. If the RCPU is
  enabled, via the ``x-rcpu`` option, the smp count is the number of Ascalon harts
  + 1. At least 1 Ascalon core must be enabled, so if the RCPU is enabled the
  minimum smp count is 2.

* ``-device loader`` The RCPU bootrom is loaded through the generic device
  loader. The firmware needs to be loaded into the RCPU memory view so the
  cpu-num must be specified. The RCPU is always the last cpu in a zero index
  list, so the ``cpu-num`` is ``-smp cpus`` - 1. In the normal case, when the
  RCPU is enabled with 8 Ascalon cores, ``cpu-num`` is 8.

* ``-serial`` The Ascalon console is always on serial interface 0, if the RCPU
  is enabled, the RCPU console will be on serial interface 1.

To run with only one Ascalon hart and no RCPU:

.. code-block:: bash

  -M tt-atlantis -smp cpus=1


To run with RCPU enabled, the Ascalon console to stdio and the RCPU console to
a file, rcpu-console.log:

.. code-block:: bash

  -M tt-atlantis,x-rcpu=on -smp cpus=9 -device loader,file=hilt-rom.elf,cpu-num=8
  -serial mon:stdio -serial file:rcpu-console.log



Known limitations
-----------------

The QEMU tt-atlantis machine does not yet model every device on the
real platform. Notably:

* There is no PCI host bridge, so virtio-pci devices cannot be
  attached. Boots that need block storage must use ``-initrd`` with
  an initramfs.
* The Atlantis platform has 5 UARTs but only ``UART1`` and, optionally,
  ``UART0`` are currently exposed on the command line serial interface.
  ``UART1`` is the Ascalon console and ``UART0`` is the RCPU console.

Supported software
------------------

The Tenstorrent Ascalon CPUs avoid proprietary or non-standard
extensions, so compatibility with existing software is generally
good. The QEMU tt-atlantis machine works with upstream OpenSBI
and Linux with default configurations.

The development board hardware will require some implementation
specific setup in firmware which is being developed and may
become a requirement or option for the tt-atlantis machine.

The RCPU will run `HILT <https://github.com/tenstorrent-riscv-software/hilt>`_,
the Tenstorrent SMC bootloader.

Debugging
----------

Ascalon and RCPU are on separate CPUClusters which allows gdb to put Ascalon
and RCPU on separate inferiors. This prevents issues with switching between
RV32 (RCPU) and RV64 (Ascalon) targets.

By default, gdb will connect to inferior 1, the Ascalon cluster and the RCPU
will be on inferior 2.

gdb does not handle multiple inferiors by default, see :ref:`gdb multicore`
for how to connect to inferior 2.
