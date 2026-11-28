# Qt translations included in the application

Copyright The Qt Company Ltd. and contributors. The distribution attribution
lists 2017–2021 The Qt Company Ltd.

Qt 6.10.2 qtbase catalogs for `de`, `ru`, `fr`, `es`, `zh_CN` and `ar`, plus
the empty English catalog, are merged into the seven matching `lhm_*.qm`
catalogs and embedded as application resources.
These translations are included even though Qt shared libraries are supplied
by the operating system.

The translation content is recorded under **BSD-3-Clause**. Preserve the full
[BSD-3-Clause conditions and disclaimer](components/qttranslations/LICENSES/BSD-3-Clause.txt)
with the above attribution in source and binary distributions. This notice
licenses no LHM-owned text or code on the author's behalf.

Basis: the official exact Qt 6.10.2 translation build explicitly assigns
`QT_COMMERCIAL_OR_BSD3` to its Translations SBOM and maps the compiled QM files
to TS source files. The corresponding Qt6.10.2 helper expands this identifier
to `LicenseRef-Qt-Commercial OR BSD-3-Clause`. The official source archive is
`qttranslations-everywhere-src-6.10.2.tar.xz`, SHA-256
`b3b3813bc9d76b545716dc8b6e659fa71b6e2bc14569e9fab6dab8b30650a644`.
The retained TS sources for all seven languages reproduce the actual input QM
files byte for byte with Qt6.10.2 `lrelease`; `components/qttranslations/reproduction.json`
records each source and QM digest. The source release
retains those source files, their build metadata and full license texts.

The distribution's broad copyright metadata calls the upstream package
GPL3-with-Qt-exception; upstream generic license-check rules have a different
fallback. These broad descriptions are preserved in the source evidence.
The exact QM/TS build assignment is the basis for the more specific entry here.
The tools' [Qt GPL exception](components/licenses/Qt-GPL-exception-1.0.txt) is
separate and is not used to invent a blanket permission for translation data.

For Qt shared libraries, actual used Core/Gui/Widgets/DBus/Concurrent/Svg and
WaylandClient headers offer `LicenseRef-Qt-Commercial OR LGPL-3.0-only OR
GPL-2.0-only OR GPL-3.0-only`. The libraries are external dependencies; selecting
an applicable alternative and satisfying its conditions remains necessary.
The LGPL3 and GPL3 full texts are included. QtTest is used only by tests; Qt
build tools are not bundled runtime executables.
