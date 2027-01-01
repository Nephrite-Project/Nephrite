.. SPDX-License-Identifier: GPL-2.0-or-later

.. _branches:

Branches and releases
=====================

Nephrite is a release of QEMU with Nephrite's changes on top. Each release of
QEMU that Nephrite has releases of its own for has a branch, named after it,
such as ``qemu-11.2.0``: it starts at QEMU's tag, whose history is QEMU's own,
and goes on with Nephrite's commits, one after the other and without merges.
The newest of them is the default branch, which changes go to.

``scripts/check-patchset.py`` checks that a branch is like this, as CI does
for every push and pull request. QEMU's tag has to be there, which ``git fetch
--no-tags`` can put where Nephrite's own tags do not clash with QEMU's::

  git fetch --no-tags https://gitlab.com/qemu-project/qemu.git \
      refs/tags/v11.2.0:refs/qemu/v11.2.0
  scripts/check-patchset.py --base refs/qemu/v11.2.0

Commits
-------

Each commit makes one change, such as a feature or a fix, as the next release
of QEMU takes them all along. Until then, what corrects an earlier commit of
the branch is a commit of its own, with a ``Fixes:`` tag that names it, as the
history of a branch that is out does not change.

``DIFFERENCES.rst`` has every difference that users can see, and the commit
that makes it also adds it there.

Moving to a new release
-----------------------

The new branch starts as a copy of the last one, whose commits then move on
top of QEMU's new tag, here from QEMU 11.2.0 to 11.3.0::

  git fetch --no-tags https://gitlab.com/qemu-project/qemu.git \
      refs/tags/v11.3.0:refs/qemu/v11.3.0
  git switch -c qemu-11.3.0 qemu-11.2.0
  git rebase -i --onto refs/qemu/v11.3.0 refs/qemu/v11.2.0

This is when the history is tidied up:

* What has a ``Fixes:`` tag for another of Nephrite's commits goes into that
  commit, as do other corrections and additions to it. Changes of the version
  number go altogether but for the last, which goes into the commit that
  brings Nephrite's version numbers.
* What QEMU has made its own is left out, with its entry in
  ``DIFFERENCES.rst``.

The commits that name Nephrite in place of QEMU conflict wherever QEMU has
changed the text since. ``scripts/nephrite-names.py`` renames what users read,
and knows what keeps QEMU's name. It settles such conflicts with QEMU's new
text, renamed, and says what it leaves to be settled by hand::

  scripts/nephrite-names.py --resolve
  git rebase --continue

QEMU's release has new text elsewhere too. Once all commits are on it, this
renames the rest, and points the links to the source at the new branch. What
it changes goes into the commits that it belongs to::

  scripts/nephrite-names.py --fix

Once the new branch is pushed, it becomes the repository's default branch.

Releases
--------

A release is a tag on the newest branch, named after the version in
``NEPHRITE_VERSION``, such as ``v0.8.0``. Pushing the tag makes CI check it,
build it, and publish it on GitHub. Nephrite's version numbers go on from one
branch to the next, and do not depend on QEMU's.
