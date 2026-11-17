==================================================
ADR 0001: Setting device properties by object id
==================================================

Status
======

Accepted.

Context
=======

QEMU offers three ways to set properties on a device: ``-device`` for
devices created on the command line, ``-global`` for every device of a
class, and ``-object`` for objects created on the command line.  None of
them can address a *particular* device that the machine creates itself.

That gap is noticeable on machines that populate their devices from a
device tree.  Those devices are created by ``machine_fdt_populate()``
from the device tree nodes handed to QEMU, so they have no command line
representation at all and end up as ``/machine/unattached/device[N]``,
with ``N`` depending on the order in which the device tree happens to be
walked.  Board specific properties can therefore only be changed by
patching the device tree blob, even though the same property can be set
on a ``-device`` instance from the command line.

``-global`` is not a substitute here: it matches on the class, so it
cannot give two instances of the same class different values, which is
exactly what an address strapping or a per-instance backing store needs.
Using a QOM path as the selector is not a substitute either: a path only
exists once the object has a parent, that is after realize for devices
created by the machine, and the path of a device tree device is not
stable.  A property, however, has to be set *before* realize, because
that is where most devices consume it.

Decision
========

``-object`` without a ``qom-type`` sets properties on an existing object
instead of creating a new one::

    -object id=<name>,<property>=<value>[,...]

The missing ``qom-type`` is the discriminator.  A ``qom-type`` that is
present but does not exist is still an error from the creation path, and
``-object help`` is unaffected.  The JSON form of ``-object`` behaves
identically; when the parsed object has no ``qom-type`` member, its
``id`` member selects the object and the remaining members become the
properties to set.

Devices created from a device tree are given an id derived from their
node name, sanitised to the characters that ``id_wellformed()`` accepts
(letters, digits, ``.``, ``_``, ``-``), so ``global-utilities@e0000``
becomes ``global-utilities.e0000`` and ``i2c@3100`` becomes
``i2c.3100``.  Only a node name that is unique among the populated nodes
becomes the device id; nodes whose name appears more than once stay
anonymous, exactly as before.

Since node names are not always unique, and because a flat name space
does not scale to large trees, every device is also indexed by its
sanitised node path, and a selector may be the full path or any
whole-component suffix of it.  ``i2c.3100``, ``soc.fffe00000.i2c.3100``
and a pasted device tree path ``soc@fffe00000/i2c@3100`` therefore all
name the same device, while ``pcie.0``, which exists under three
different ``pcie`` bridges, is rejected with the list of candidates.

Properties are applied from ``qdev_realize()``, immediately before the
``realized`` property is set, so they take precedence over the device
tree properties, which are applied by the device tree interface before
realize, and over ``-global``, which is applied when the device is
created.  A selector that did not match any device is reported as a
fatal error after the machine has been initialised, together with the
ids that were seen, so that a typo does not silently leave a property
unset.

Because the property is applied through the normal property machinery,
backend references work as they do for ``-device``: ``drive=``,
``chardev=``, ``netdev=`` and ``audiodev=`` resolve names that were
created by the corresponding command line options, which are parsed long
before any device is realised.

Consequences
============

* Machines whose devices all come from the command line or from the board
  code are unaffected: they have no ids, so the new lookup finds
  nothing.  ``-global`` keeps its meaning and its precedence.
* Devices created from a device tree that used to be reachable only
  through ``/machine/unattached/device[N]`` now have an id and a stable
  QOM path under ``/machine/peripheral/<id>``.  Nothing in the device
  tree population path depends on the old path, and duplicate node names
  keep the old behaviour.
* A device created with ``-device ...,id=foo`` can also be addressed with
  ``-object id=foo,...``.  That is a side effect of applying the
  properties from ``qdev_realize()``, not a goal: the properties could
  simply have been given to ``-device`` in the first place.
* The selector is matched by name, not by device tree node, so it is
  independent of the order in which nodes are populated.

Alternatives considered
=======================

A separate ``-set-object`` option
    Rejected in favour of reusing ``-object``: creating an object and
    configuring an object are the same concept, and overloading the
    option avoids a second option with the same ``id=`` syntax.

``-global`` with a path or id selector
    Rejected: ``-global`` is applied when the device is created, where
    the device tree node of a device is not known yet, and it is
    documented and implemented as a class-wide mechanism.

``-device`` with a QOM path
    Rejected: ``-device`` creates devices, so it would need a dummy
    driver token, and it runs after board initialisation, which is too
    late for properties consumed at realize time.

Selecting by QOM path only
    Rejected for now: the path does not exist before realize for devices
    created by the machine, and the device tree path is the natural name
    for a device tree device.  A path based selector could be added later
    for objects that already exist.

A ``qemu,id`` property in the device tree
    Rejected: it would require patching the device tree for the very
    reason this mechanism exists, and it would not work for devices the
    machine creates from other sources.

Precomputing the shortest unique node name suffix
    Rejected in favour of matching suffixes at lookup time: the suffix
    length depends on which nodes create devices, so it cannot be
    computed without first walking the whole tree, and the resulting
    names would change as unrelated devices are added.
