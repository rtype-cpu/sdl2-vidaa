# DirectFB headers

The headers of [DirectFB](https://github.com/deniskropp/DirectFB) 1.4.2 (commit
`1c43021d7f7664dfd5d5cc979ae5079a22d0f646`) that the screen driver includes, and nothing else of
DirectFB. They are (c) 2001-2009 The world wide DirectFB Open Source Community (directfb.org) and
(c) 2000-2004 Convergence (integrated media) GmbH, written by Denis Oliver Kropp, Andreas Hundt, Sven
Neumann, Ville Syrjälä and Claudio Ciccani, under the GNU Lesser General Public License 2.1 (`COPYING`).

`directfb.h`, `directfb_version.h`, `direct/build.h` and `direct/interface.h` are the ones DirectFB's
own build generates, made here by hand for a 32-bit ARM Linux target; the rest are unchanged.

No DirectFB library is linked in: the driver loads the TV's own `libdirectfb-1.4.so.0` at run time.
