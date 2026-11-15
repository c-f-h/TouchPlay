# Third-party notices

TouchPlay links the following unmodified libraries statically. Exact source URLs
and SHA-256 values are in `tools/dependencies.json`; `tools/bootstrap.ps1` retrieves
and verifies those source distributions. No downloaded build tool is shipped.

* TagLib 2.1.1, Copyright Scott Wheeler and other contributors. Used under the
  Mozilla Public License 2.0, included in `licenses/TagLib-MPL-2.0.txt`.
  Corresponding source: https://github.com/taglib/taglib/tree/v2.1.1 . The exact
  source archive is available from the locked URL; it can also be obtained with
  the bootstrap alongside this application's source. TouchPlay makes no changes
  to TagLib covered files.
* utf8cpp 4.0.6, Copyright 2006 Nemanja Trifunovic. Boost Software License 1.0;
  the original notice and license are in `licenses/utf8cpp.txt`.
* cpp-httplib 0.18.3, Copyright (c) 2024 Yuji Hirose. MIT license below.
* JSON for Modern C++ 3.11.3, Copyright (c) 2013-2023 Niels Lohmann. MIT license
  below. The complete source header, including its bundled third-party notices,
  is also included as `licenses/json-source-and-notices.hpp`.

## MIT license (cpp-httplib and JSON for Modern C++)

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.
