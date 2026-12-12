[![License: GPL-2.0-or-later](https://img.shields.io/badge/License-GPL%20v2+-blue.svg)](LICENSE.md)
[![Build and run tests](https://github.com/kodi-pvr/pvr.hts/actions/workflows/build.yml/badge.svg?branch=Q)](https://github.com/kodi-pvr/pvr.hts/actions/workflows/build.yml)
[![Build Status](https://dev.azure.com/teamkodi/kodi-pvr/_apis/build/status/kodi-pvr.pvr.hts?branchName=Q)](https://dev.azure.com/teamkodi/kodi-pvr/_build/latest?definitionId=62&branchName=Q)
[![Build Status](https://jenkins.kodi.tv/view/Addons/job/kodi-pvr/job/pvr.hts/job/Q/badge/icon)](https://jenkins.kodi.tv/blue/organizations/jenkins/kodi-pvr%2Fpvr.hts/branches/)

# Tvheadend PVR addon for Kodi

This is a [Kodi](https://kodi.tv) PVR addon for connecting to a [tvheadend](https://tvheadend.org) backend.

## Build instructions

When building the addon you have to use the correct branch depending on which version of Kodi you're building against.
If you want to build the addon to be compatible with the latest kodi `master` commit, you need to checkout the branch with the current kodi codename.
Also make sure you follow this README from the branch in question.

### Linux

The following instructions assume you will have built Kodi already in the `kodi-build` directory 
suggested by the README.

1. `git clone --branch master https://github.com/xbmc/xbmc.git`
2. `git clone https://github.com/kodi-pvr/pvr.hts.git`
3. `cd pvr.hts && mkdir build && cd build`
4. `cmake -DADDONS_TO_BUILD=pvr.hts -DADDON_SRC_PREFIX=../.. -DCMAKE_BUILD_TYPE=Debug -DCMAKE_INSTALL_PREFIX=../../xbmc/kodi-build/addons -DPACKAGE_ZIP=1 ../../xbmc/cmake/addons`
5. `make`

The addon files will be placed in `../../xbmc/kodi-build/addons` so if you build Kodi from source and run it directly 
the addon will be available as a system addon.

##### Useful links

* [Kodi's PVR user support](https://forum.kodi.tv/forumdisplay.php?fid=167)
* [Kodi's PVR development support](https://forum.kodi.tv/forumdisplay.php?fid=136)

## TLS (HTSP over TLS and HTTPS)

Needs a Tvheadend with TLS support (`--htsps_port`, `--https_port`, `--tls_cert`). In the instance settings enable
*Use TLS (HTSP/HTTPS)* and set the *TLS port for HTSP* (default 9444) and the *HTTPS port* (default 9443). The
certificate chain and the host name (SAN / CN, IP SANs) of the server are verified (TLS 1.2 or newer, SNI) against
Kodi's CA bundle; for a self-signed server or a private CA select its certificate (PEM) in *Trusted certificate*, which
then is the only trust anchor. *Verify server certificate* off accepts any certificate. A failed handshake is logged
and notified. All HTTP URLs (WHEP, recordings, images) then use https and the HTTPS port; for inputstream.whep the
properties `tls_verify` and `ca_file` are set. Kodi's own HTTP stack cannot use a CA file: for images and `/dvrfile`
its peer check is switched off for the server when a trusted PEM is set or the verification is off.
