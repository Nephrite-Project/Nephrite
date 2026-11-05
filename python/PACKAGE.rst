Nephrite Python Tooling
=======================

This package provides the tooling used by the Nephrite project to build,
configure, and test Nephrite. It comes from QEMU, whose name it keeps. It is not a fully-fledged SDK and it is subject
to change at any time.

Usage
-----

The ``qemu.qmp`` subpackage provides a library for communicating with
QMP servers. The ``qemu.machine`` subpackage offers rudimentary
facilities for launching and managing Nephrite processes. Refer to each
package's documentation
(``>>> help(qemu.qmp)``, ``>>> help(qemu.machine)``)
for more information.

Contributing
------------

This package is a part of the Nephrite source tree. Report bugs and send
changes through the issues and pull requests of
`<https://github.com/Nephrite-Project/Nephrite>`_.

Optional packages necessary for running code quality analysis for this
package can be installed with the optional dependency group "devel":
``pip install qemu[devel]``.

``make develop`` can be used to install this package in editable mode
(to the current environment) *and* bring in testing dependencies in one
command.

``make check`` can be used to run the available tests.
