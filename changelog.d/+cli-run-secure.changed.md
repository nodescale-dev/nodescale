In a secure build, `nodescale.cli.run()` runs only the console lines the gateway may run over the mesh, and raises `OSError` (`EPERM`) for any other.
