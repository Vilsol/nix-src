> [!NOTE]
> This is an **unofficial fork** of [Determinate Nix](https://github.com/DeterminateSystems/nix-src) 3.26.0 that evaluates faster. It is not
> affiliated with Determinate Systems. Please report problems with it here, not there.
>
> Evaluating one NixOS desktop configuration, 8 threads, Ryzen 5 7600X, warm caches:
>
> | | Time (median) | Instructions |
> |---|---|---|
> | Determinate Nix 3.26.0 | 6.4 s | 147 billion |
> | This fork | 4.0 s | 76 billion |
> | This fork, built with a recorded compiler profile | 3.6-3.9 s | 64 billion |
>
> It needs about 20% less memory for that. Set `eval-cores = 8` (or 0 for all), the default is one thread.
>
> **What is different:** derivations are written without intermediate steps and repeated ones are recognised, attribute sets share more, the
> parser, JSON and regular expressions are faster, sources are added to the store in the background, binary caches are asked at the same time,
> and threads that wait for each other in a circle are reported instead of hanging. See the commits for details and measurements.
>
> **Since December 26, 2026:**
>
> - Parsed files are kept in `~/.cache/nix/parse-cache-v1` (at most 256 MiB, setting `parse-cache-size`, 0 turns it off), and a flake is
>   evaluated while its source is still being sent to the daemon.
> - The daemon keeps the hashes of derivations in a new table of its database, `DrvHashesV1`, instead of computing them again for every
>   connection. Other versions of Nix ignore the table. The first change after installing this version still takes the old time.
> - Sandboxes with thousands of inputs are reused from build to build, and outputs are read once instead of three times.
> - `nix flake update` fetches all inputs at the same time, with half as many requests to GitHub: 9.9 instead of 43.9 s for 24 inputs. It
>   needs more memory for that, up to 1 GB.
>
> `nix build` of a NixOS desktop system after a change, compared with the version of this fork from December 25, 3 cores:
>
> | Changed | Before | Now |
> |---|---|---|
> | nothing that matters | 2.6 s | 2.1 s |
> | a variable | 4.9 s | 3.0 s |
> | a service | 6.0 s | 3.8 s |
> | a package | 9.8 s | 5.9 s |
>
> **Tested:** 66,000 derivations of Nixpkgs and a NixOS configuration are the same as with 3.26.0, as are values and errors of some 10,000 random
> programs. Unit and functional tests pass, also in a virtual machine
> with Linux 6.1 and 6.18. Not tested: macOS, S3 stores, file systems other than ext4.
>
> **Known differences:** errors about sources that can't be written come later. Calls through `mapAttrs` nest less deeply, which changes some
> error traces and when `max-call-depth` is reached. Debug and trace output of internal steps can differ.
>
> The changes were written with the help of AI.

<p align="center">
  <a href="https://determinate.systems" target="_blank"><img src="https://raw.githubusercontent.com/determinatesystems/.github/main/.github/banner.jpg"></a>
</p>
<p align="center">
  &nbsp;<a href="https://determinate.systems/discord" target="_blank"><img alt="Discord" src="https://img.shields.io/discord/1116012109709463613?style=for-the-badge&logo=discord&logoColor=%23ffffff&label=Discord&labelColor=%234253e8&color=%23e4e2e2"></a>&nbsp;
  &nbsp;<a href="https://bsky.app/profile/determinate.systems" target="_blank"><img alt="Bluesky" src="https://img.shields.io/badge/Bluesky-0772D8?style=for-the-badge&logo=bluesky&logoColor=%23ffffff"></a>&nbsp;
  &nbsp;<a href="https://hachyderm.io/@determinatesystems" target="_blank"><img alt="Mastodon" src="https://img.shields.io/badge/Mastodon-6468fa?style=for-the-badge&logo=mastodon&logoColor=%23ffffff"></a>&nbsp;
  &nbsp;<a href="https://twitter.com/DeterminateSys" target="_blank"><img alt="Twitter" src="https://img.shields.io/badge/Twitter-303030?style=for-the-badge&logo=x&logoColor=%23ffffff"></a>&nbsp;
  &nbsp;<a href="https://www.linkedin.com/company/determinate-systems" target="_blank"><img alt="LinkedIn" src="https://img.shields.io/badge/LinkedIn-1667be?style=for-the-badge&logo=linkedin&logoColor=%23ffffff"></a>&nbsp;
</p>

# The Determinate Nix CLI

[![CI](https://github.com/DeterminateSystems/nix-src/workflows/CI/badge.svg)](https://github.com/DeterminateSystems/nix-src/actions/workflows/ci.yml)

**Nix** is a powerful [language], [package manager][package-management], and [build tool][cli] for [macOS](#macos), [Linux](#linux), and other Unix systems.
It enables you to create fully reproducible [development environments][envs], to build [packages] in sandboxed environments, to build entire Linux systems using [NixOS], and much more.

[**Determinate Nix**][det-nix] is a downstream distribution of [Nix][upstream] created and maintained by [Determinate Systems][detsys].
It has two components:

- The Determinate Nix CLI, a distribution of the Nix CLI built from this repository.
    It's based on the [upstream Nix CLI][upstream] and continuously rebased against it, but adds a wide variety of [features] and [improvements][changelog].
- [Determinate Nixd][dnixd] is a useful daemon for Linux and macOS that handles vital tasks like configuration and enterprise certificate management.

Determinate Nix is built on SOC-2-Type-II-compliant infrastructure using [Determinate Secure Packages][secure-packages], released via a carefully orchestrated process, and, for Determinate Systems customers, backed by formal security response SLAs that meet stringent compliance standards.

> [!NOTE]
> Determinate Nix, by definition, consists of _both_ the components listed above.
> While it's possible to use the code in this repository to run just our downstream Nix CLI, we do _not_ officially support this experience and provide none of the guarantees or SLAs that we provide for Determinate Nix proper.

Determinate Nix is part of the [Determinate platform][determinate], which also includes [FlakeHub], a secure flake repository with features like [FlakeHub Cache][cache], [private flakes][private-flakes], and [semantic versioning][semver] (SemVer) for [flakes].

## Installing Determinate Nix

You can install Determinate Nix on [macOS](#macos), non-NixOS [Linux](#linux) and WSL, and [NixOS](#nixos).

### macOS

On macOS, we recommend using the graphical installer from Determinate Systems.
Click [here][gui] to download and run it.

### Linux

On Linux, including Windows Subsystem for Linux (WSL), we recommend installing Determinate Nix using [Determinate Nix Installer][installer]:

```shell
curl -fsSL https://install.determinate.systems/nix | sh -s -- install
```

### NixOS

On [NixOS], we recommend following our [dedicated installation guide][nixos-install].
We also provide both [Amazon Machine Images][amis] (AMIs) and [ISOs] for using Determinate on NixOS.

## Other resources

Nix was created by [Eelco Dolstra][eelco] and developed as the subject of his 2006 PhD thesis, [The Purely Functional Software Deployment Model][thesis].
Today, a worldwide developer community contributes to Nix and the ecosystem that has grown around it.

- [Zero to Nix][z2n], Determinate Systems' guide to Nix and [flakes] for beginners
- [Nixpkgs], a collection of well over 100,000 software packages that you can build and manage using Nix
- [NixOS] is a Linux distribution that can be configured fully declaratively
- The Nix, Nixpkgs, and NixOS community on [nixos.org][website]

## Reference

The primary documentation for Determinate and Determinate Nix is available at [docs.determinate.systems][determinate].
For deeply technical reference material, see the [Determinate Nix manual][manual] which is based on the upstream Nix manual.

## License

[Upstream Nix][upstream] is released under the [LGPL v2.1][license] license.
[Determinate Nix][det-nix] is also released under LGPL v2.1 in accordance with the terms of the upstream license.

## Contributing

Check the [contributing guide][contributing] if you want to get involved with developing Nix.

[amis]: https://docs.aws.amazon.com/AWSEC2/latest/UserGuide/AMIs.html
[cache]: https://docs.determinate.systems/flakehub/cache
[changelog]: https://determinate.systems/blog/categories/changelog
[cli]: https://manual.determinate.systems/command-ref/new-cli/nix.html
[contributing]: ./CONTRIBUTING.md
[det-nix]: https://docs.determinate.systems/determinate-nix
[determinate]: https://docs.determinate.systems
[detsys]: https://determinate.systems
[dnixd]: https://docs.determinate.systems/determinate-nix#determinate-nixd
[eelco]: https://determinate.systems/people/eelco-dolstra
[envs]: https://zero-to-nix.com/concepts/dev-env
[features]: https://docs.determinate.systems/determinate-nix/#special-features
[flakehub]: https://flakehub.com
[flakes]: https://zero-to-nix.com/concepts/flakes
[gui]: https://install.determinate.systems/determinate-pkg/stable/Universal
[installer]: https://github.com/DeterminateSystems/nix-installer
[isos]: https://github.com/DeterminateSystems/nixos-iso
[language]: https://zero-to-nix.com/concepts/nix-language
[license]: ./COPYING
[manual]: https://manual.determinate.systems
[nixpkgs]: https://github.com/NixOS/nixpkgs
[nixos]: https://github.com/NixOS/nixpkgs/tree/master/nixos
[nixos-install]: https://docs.determinate.systems/guides/nixos-installation
[packages]: https://zero-to-nix.com/concepts/packages
[package-management]: https://zero-to-nix.com/concepts/package-management
[private-flakes]: https://docs.determinate.systems/flakehub/private-flakes
[secure-packages]: https://determinate.systems/secure-packages
[semver]: https://docs.determinate.systems/flakehub/concepts/semver
[thesis]: https://edolstra.github.io/pubs/phd-thesis.pdf
[upstream]: https://github.com/NixOS/nix
[website]: https://nixos.org
[z2n]: https://zero-to-nix.com
