# Stock NVIDIA 610.43.02 installer

The closed `NVIDIA-Linux-x86_64-610.43.02.run` is NVIDIA's property
(~440 MiB) and is **not stored in git**. Fetch it from NVIDIA:

```sh
./fetch-driver.sh
```

That writes:

```text
vendor/NVIDIA-Linux-x86_64-610.43.02.run
```

`install_90hx.sh` and `install_gr_unlock.sh` call this automatically
when you do not pass a `.run` path.
