# Documentation

The documentation has two parts, and is made into one site, published at
<https://pgit.github.io/anyhttp/>:

* the **guide**: the `.rst` files in here, written by hand.
  [`programmers-guide.rst`](programmers-guide.rst) is the place to start, and the others are about
  how it all works. Its code is in [`snippets.cpp`](snippets.cpp) and [`examples/`](examples), which
  are compiled with every build, and [`test/test_docs.cpp`](../test/test_docs.cpp) runs it.
* the **reference**: [`reference.rst`](reference.rst) says what goes where, and the content comes
  from the comments in the public headers in [`include/anyhttp`](../include/anyhttp).

The `.md` files in here are working notes, which the site links to rather than includes, see
[`notes.rst`](notes.rst).

## Making it

```sh
cmake --preset build
cmake --build build --target docs
```

The pages end up in `build/docs/html`, with `index.html` to start from. It takes
[Doxygen](https://www.doxygen.nl), [Sphinx](https://www.sphinx-doc.org),
[Breathe](https://breathe.readthedocs.io) and the
[Read the Docs theme](https://sphinx-rtd-theme.readthedocs.io). Doxygen comes from the system, the
rest the target installs itself, the first time it runs, at the versions
[requirements.txt](requirements.txt) pins, into a virtual environment in `build/docs/venv`. That
takes the network, and Python's `venv` module. The devcontainer has both; on Debian that is:

```sh
apt-get install doxygen python3-pip python3-venv
```

The target is not part of a regular build, and not there at all where CMake finds no `doxygen` or no
`python3`, or was told `ANYHTTP_BUILD_DOCS=OFF`. Doxygen reads `corosio/runtime.hpp` and
`corosio/timer.hpp` for the runtime layer, and needs nothing that the tree was configured with.

## Writing it

Warnings are errors in both tools, so a public symbol without a comment, a parameter without a
`\param` or a reference that goes nowhere fails the build, and with it a pull request.

* A new public symbol goes into [`reference.rst`](reference.rst), as nothing puts it there by itself.
  What a public header has for the library's own use goes between `\cond internal` and `\endcond`.
* In a comment, Doxygen takes `http::...` and `https://` for a link, and `\c` of either, or of a word
  that starts with `[`, comes out empty, which neither tool warns about. So write `errors::...`, as
  that is the spelling the API has anyway, and `<tt>[...]</tt>`.
* The runtime layer comes from `corosio/runtime.hpp` as everything else does, the codes of
  `errors::` each with `\hideinitializer`. `results` and `error_code` are using-declarations, which
  Breathe can't show, so `reference.rst` declares them itself; keep those in step with the header.
* Code in the guide comes from `snippets.cpp`, between a `// [name]` and a `// [name-end]` comment,
  and is shown with `literalinclude`. Only pseudo code is written in place.
* In a page, names link to the reference with `` :cpp:func:`Session::submit` `` and the like, and
  files of the repository with `` :src:`src/server.cpp` ``.
* In prose, the libraries are Asio, Corosio and Capy. `ASIO` and `COROSIO` were the I/O runtimes,
  the values of `ANYHTTP_API` before there was only one, and stay in what is history. Capy is named
  only where Capy itself is meant.

[`Doxyfile.in`](Doxyfile.in) configures Doxygen and [`conf.py`](conf.py) configures Sphinx.
