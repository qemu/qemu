Security
========

Overview
--------

This chapter explains the security requirements that QEMU is designed to meet
and principles for securely deploying QEMU.

Security Requirements
---------------------

QEMU supports many different use cases, some of which have stricter security
requirements than others.  The community has agreed on the overall security
requirements that users may depend on.  These requirements define what is
considered supported from a security perspective.

Virtualization Use Case
'''''''''''''''''''''''

The virtualization use case covers cloud and virtual private server (VPS)
hosting, as well as traditional data center and desktop virtualization.  These
use cases rely on hardware virtualization extensions to execute guest code
safely on the physical CPU at close-to-native speed.

The following entities are untrusted, meaning that they may be buggy or
malicious:

- Guest
- User-facing interfaces (e.g. VNC, SPICE, WebSocket)
- Network protocols (e.g. NBD)
- User-supplied files (e.g. disk images, kernels, device trees)
- Passthrough devices (e.g. PCI, USB)

Bugs affecting these entities are evaluated on whether they can cause damage in
real-world use cases and treated as security bugs if this is the case.

To be covered by this security support policy you must:

- use a virtualization accelerator like KVM or HVF
- use one of the machine types listed below

It may be possible to use other machine types with a virtualization
accelerator to provide improved performance with a trusted guest
workload, but any machine type not listed here should not be
considered to be providing guest isolation or security guarantees,
and falls under the "non-virtualization use case".

Supported machine types for the virtualization use case, by target architecture:

aarch64
  ``virt``
i386, x86_64
  ``microvm``, ``xenfv``, ``xenpv``, ``xenpvh``, ``pc``, ``q35``
s390x
  ``s390-ccw-virtio``
loongarch64:
  ``virt``
ppc64:
  ``pseries``
riscv32, riscv64:
  ``virt``

Non-virtualization Use Case
'''''''''''''''''''''''''''

The non-virtualization use case covers emulation using the Tiny Code Generator
(TCG).  In principle the TCG and device emulation code used in conjunction with
the non-virtualization use case should meet the same security requirements as
the virtualization use case.  However, for historical reasons much of the
non-virtualization use case code was not written with these security
requirements in mind.

Bugs affecting the non-virtualization use case are not considered security
bugs at this time.  Users with non-virtualization use cases must not rely on
QEMU to provide guest isolation or any security guarantees.

Security boundary scope
'''''''''''''''''''''''

Even where a flaw affects the virtualization use case described above,
not all scenarios will be considered in scope. The following guidelines
are used to evaluate whether to apply the full security process, or treat
an issue as a normal bug.

* **assert** / **abort**. If triggering the code path requires kernel
  privileges (or root account access) in the guest, asserts/aborts in
  QEMU are a self inflicted denial of service. These will **not** be
  treated as security flaws, at most hardening bugs. If triggering the
  code path can be done by an unprivileged guest OS account, this
  **may** justify handling as a security bug.

* **vhost-user/vfio-user backends**. The backend processes have
  shared memory regions co-mapped with the QEMU process. The intent
  of the process separation is operational resilience & flexibility
  and allowing for independent software suppliers. There is not
  considered to be security boundary between QEMU and the vhost-user
  & vfio-user backends. Thus flaws in the backends which can cause
  crashes / undesirable behaviour in QEMU will **not** be treated as
  security flaws, but should be fixed as hardening bugs.

* **virtio-gpu** with 3D acceleration. While VirtIO is generally
  preferred for the virtualisation use case we make an exception for
  3D acceleration given the potentially large attack surface it
  presents. You should only use 3D acceleration with trusted guests.

* **memory allocation bounds**. There are many ways in which a QEMU
  process can legitimately consume an amount of memory that is
  significantly larger than the assigned guest RAM. QEMU's worst
  case memory usage should be considered effectively unbounded. As
  such the QEMU deployment on the host should account for the
  possibility of large memory peaks and apply countermeasures to
  provide continuity of host operations. It is typical for the Linux
  OOM killer to reap the process triggering host memory overcommit
  in the case of excessive usage, offering a degree of protection.
  As such, bugs which can lead to excessive/unbounded memory allocations
  will usually not be classified as security flaws, but should be
  fixed as hardening bugs.

* **degraded guest behaviour**. There are a set of bugs which can
  lead guest hardware devices to misbehave. For example, a flawed
  virtual IOMMU operation may not offer the guest device isolation
  that would otherwise be expected. If a guest triggered exploit
  requires kernel privileges (or root account access), and leads
  to sub-optimal behaviour of the virtual device this is considered
  a self inflicted service degradation. These will **not** be
  treated as security flaws, at most hardening bugs. If triggering
  the code path can be done by an unprivileged guest OS account,
  this may justify handling as a security bug.

* **nested virtualization**. The scope for nested virtualization
  is to prevent a level 2 guest from breaking out into a level
  1 guest. As noted above, a number of scenarios exclude security
  handling for flaws only exploitable by the guest kernel / root
  account with affect the guest's own service/availability. In the
  context of nested virtualization with PCI device assignment, it
  may may be possible for a level 2 guest kernel to trigger flaws
  that affect the level 0 QEMU process. While these bugs should be
  fixed, they will not be triaged as security flaws at this time.

* **migration/snapshots**. The user must deploy QEMU following the
  design principles described in the Architecture section to ensure
  that the migration stream is secure. Plain manipulation of the
  stream is not considered to be an attack vector. This means that:

  * Migration failures and snapshot load failures are part of normal
    operation; these are not bugs as long as the source virtual
    machine or savevm file are still functional.
  * Aborts, crashes or misbehaviour of the destination QEMU due to an
    externally manipulated migration stream are bugs, but not security
    issues.
  * A crash of the destination QEMU that can be triggered by a guest
    manipulating a device on the source QEMU before a migration may be
    a security issue, if it meets the other criteria we document for
    security issues.

* **uninitialized stack variables**. If the bug scenario relies on
  undefined behaviour from stack variables that lack explicit
  initialization, it will not usually be considered a security flaw.
  The build system adds '-ftrivial-auto-var-init=zero', which is
  available in both the supported compilers (GCC and CLang) and
  ensures all stack variables have implicit zero-initializers.
  This eliminates undefined behaviour and usually gives the
  correct desired initialization value, eliminating most of the
  bug scenarios wrt uninitialized stack variables.

* **low severity impact**. As a catch all rule, issues which
  are judged to have a "low" severity impact on the system will
  usually not justify handling as security bugs, nor assignment
  of CVEs. They will be fixed as routine bugs when time allows.

Security status reporting
'''''''''''''''''''''''''

The QEMU project annotates types to explicitly state whether they are
considered to provide a security boundary or not. For machine, accelerator
and device types, only those annotated with the "secure" flag will be
eligible for CVE assignment. Annotations will be extended to other backend
and object types over time, to make their security status explicit.

It is possible to control or identify the usage of types that do not offer
an explicit security boundary using the ``insecure-input`` parameter to the
``-compat`` argument, which accepts three values:

 * accept: usage of any type will be permitted. This is the current
   and historical default behaviour
 * warn: usage of types not explicitly declared secure will result
   in a warning message, but still be permitted.
 * reject: usage of types not explicitly declared secure will result
   in an error message, and will not be permitted.

The compatibility policy will be honoured both at initial startup of
QEMU and during any runtime alterations made with monitor commands.

The status of any type class can be queried at runtime using the
``qom-list-types`` command, whose returned information will flag any
types declared as secure. The ``query-machines`` command will also
reflect this same information for machine types.

Machine type, accelerator and device security status can be queried
using ``-machine help``, ``-accel help`` and ``-device help`` command
line options respectively.

Setting the ``.secure`` field to ``true`` in the ``TypeInfo``
instance for an Object class, declares that the type aims to provide
a security boundary.

Architecture
------------

This section describes the design principles that ensure the security
requirements are met.

Guest Isolation
'''''''''''''''

Guest isolation is the confinement of guest code to the virtual machine.  When
guest code gains control of execution on the host this is called escaping the
virtual machine.  Isolation also includes resource limits such as throttling of
CPU, memory, disk, or network.  Guests must be unable to exceed their resource
limits.

QEMU presents an attack surface to the guest in the form of emulated devices.
The guest must not be able to gain control of QEMU.  Bugs in emulated devices
could allow malicious guests to gain code execution in QEMU.  At this point the
guest has escaped the virtual machine and is able to act in the context of the
QEMU process on the host.

Guests often interact with other guests and share resources with them.
A malicious guest must not gain control of other guests or access
their data.  Disk image files and network traffic must be protected
from other guests, users and processes unless explicitly shared with
them by the user.

Principle of Least Privilege
''''''''''''''''''''''''''''

The principle of least privilege states that each component only has access to
the privileges necessary for its function.  In the case of QEMU this means that
each process only has access to resources belonging to the guest.

The QEMU process should not have access to any resources that are inaccessible
to the guest.  This way the guest does not gain anything by escaping into the
QEMU process since it already has access to those same resources from within
the guest.

Following the principle of least privilege immediately fulfills guest isolation
requirements.  For example, guest A only has access to its own disk image file
``a.img`` and not guest B's disk image file ``b.img``.

In reality certain resources are inaccessible to the guest but must be
available to QEMU to perform its function.  For example, host system calls are
necessary for QEMU but are not exposed to guests.  A guest that escapes into
the QEMU process can then begin invoking host system calls.

New features must be designed to follow the principle of least privilege.
Should this not be possible for technical reasons, the security risk must be
clearly documented so users are aware of the trade-off of enabling the feature.

Isolation mechanisms
''''''''''''''''''''

Several isolation mechanisms are available to realize this architecture of
guest isolation and the principle of least privilege.  With the exception of
Linux seccomp, these mechanisms are all deployed by management tools that
launch QEMU, such as libvirt.  They are also platform-specific so they are only
described briefly for Linux here.

The fundamental isolation mechanism is that QEMU processes must run as
unprivileged users.  Sometimes it seems more convenient to launch QEMU as
root to give it access to host devices (e.g. ``/dev/net/tun``) but this poses a
huge security risk.  File descriptor passing can be used to give an otherwise
unprivileged QEMU process access to host devices without running QEMU as root.
It is also possible to launch QEMU as a non-root user and configure UNIX groups
for access to ``/dev/kvm``, ``/dev/net/tun``, and other device nodes.
Some Linux distros already ship with UNIX groups for these devices by default.

- SELinux and AppArmor make it possible to confine processes beyond the
  traditional UNIX process and file permissions model.  They restrict the QEMU
  process from accessing processes and files on the host system that are not
  needed by QEMU.

- Resource limits and cgroup controllers provide throughput and utilization
  limits on key resources such as CPU time, memory, and I/O bandwidth.

- Linux namespaces can be used to make process, file system, and other system
  resources unavailable to QEMU.  A namespaced QEMU process is restricted to only
  those resources that were granted to it.

- Linux seccomp is available via the QEMU ``--sandbox`` option.  It disables
  system calls that are not needed by QEMU, thereby reducing the host kernel
  attack surface.

- Transport Layer Security (TLS) protocol can be used to ensure authenticity and
  encryption of the live migration connection where the network is untrusted.

Sensitive configurations
------------------------

There are aspects of QEMU that can have security implications which users &
management applications must be aware of.

Monitor console (QMP and HMP)
'''''''''''''''''''''''''''''

The monitor console (whether used with QMP or HMP) provides an interface
to dynamically control many aspects of QEMU's runtime operation. Many of the
commands exposed will instruct QEMU to access content on the host file system
and/or trigger spawning of external processes.

For example, the ``migrate`` command allows for the spawning of arbitrary
processes for the purpose of tunnelling the migration data stream. The
``blockdev-add`` command instructs QEMU to open arbitrary files, exposing
their content to the guest as a virtual disk.

Unless QEMU is otherwise confined using technologies such as SELinux, AppArmor,
or Linux namespaces, the monitor console should be considered to have privileges
equivalent to those of the user account QEMU is running under.

It is further important to consider the security of the character device backend
over which the monitor console is exposed. It needs to have protection against
malicious third parties which might try to make unauthorized connections, or
perform man-in-the-middle attacks. Many of the character device backends do not
satisfy this requirement and so must not be used for the monitor console.

The general recommendation is that the monitor console should be exposed over
a UNIX domain socket backend to the local host only. Use of the TCP based
character device backend is inappropriate unless configured to use both TLS
encryption and authorization control policy on client connections.

In summary, the monitor console is considered a privileged control interface to
QEMU and as such should only be made accessible to a trusted management
application or user.

Block device network protocols (NBD, NFS, etc.)
'''''''''''''''''''''''''''''''''''''''''''''''

When using QEMU to access remote storage over a network (such as QEMU
acting as an NBD or NFS client) or to provide remote storage access
(such as QEMU acting as an NBD server), it is important to realize
that an unencrypted connection can allow any external process a
potential attack vector via the network port. When possible, QEMU
should be configured to require TLS to prevent a man-in-the-middle
attack, as well as use x509 client certificates with the
tls-creds-x509 object set with 'verify-peer=on' to check that the peer
is allowed to connect. It may also be worth using 'tls-authz' to
filter which certificates are allowed if the CA issues certs more
broadly.

Proper hardening of network connections cannot prevent a client from
violating protocol, but does increase the complexity of an attack,
because a malicious actor must first find a way to convince an
authenticated client to send the bytes that will trigger any QEMU
misbehavior.  Use of a hardened connection is therefore an
environmental factor used in determining the risk and severity of a
network-triggered bug.

Migration (including live updates and snapshots)
''''''''''''''''''''''''''''''''''''''''''''''''

The act of moving a guest around via the various migration mechanisms
requires careful consideration of security boundaries being crossed.
A live migration must only be allowed to occur if measures are in
place to secure the transport being used against access or
modification. In some configurations QEMU supports encryption of the
migration stream. For setups that don't make use of this feature, it's
the network owner's responsibility to provide proper isolation.

For the non-live modalities such as snapshots, the media used to store
the migration data (e.g. qcow2 file) must be accessible only to the
entity in control of the migration infrastructure (e.g. cloud
administrator or virtual machine management software). The guest owner
is explicitly excluded in order to safeguard the infrastructure
provider as well as avoid security policy conflicts. Moreover, end
users operating QEMU directly should take care to only load a snapshot
or migration from media originating from a trusted source.
