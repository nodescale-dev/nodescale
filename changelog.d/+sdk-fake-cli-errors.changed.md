The SDK's laptop fake of `cli.run()` raises `RuntimeError` inside `dm.batch()`, as a node does, and its errors carry the node's own words ("unknown command", "empty command", `[Errno 1] EPERM`).
