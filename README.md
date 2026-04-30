# servman

A minimal PID 1 init system for Linux, written in C from scratch as a final year project.

Manages service lifecycle (start/stop/restart/reload), dependency ordering, cgroup v2 resource limits, per-service logging with rotation, and exposes a Unix socket control channel via `servmanctl`.

---
## Dependencies

``` gcc, glibc, make ```

## Building

```
make
```

## servmanctl

```bash
servmanctl start   <service>
servmanctl stop    <service>
servmanctl restart <service>
servmanctl status  <service>
servmanctl list
servmanctl reload-config
servmanctl reboot / poweroff / halt
```

## Service Files

Drop a `.service` file in `/etc/servman/`, symlink it into `/etc/servman/enabled/` to enable it.

```ini
Name        = myapp
Description = My application
Exec        = /usr/local/bin/myapp --port 8080
After       = database
Restart     = 3
RestartSec  = 5
MemoryLimit = 512M
CPUShares   = 512
```

*Final year project — Linux systems programming in C.*
