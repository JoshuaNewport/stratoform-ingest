# Deployment

One systemd unit per daemon. Each daemon owns its own data directory under
`$SC_DATA_ROOT` (default `/srv/stratoform/data`) and refuses to start if that
directory belongs to, contains, or lies inside another daemon's directory.

```bash
sudo useradd --system --home /srv/stratoform --shell /usr/sbin/nologin stratoform
sudo install -d -o stratoform -g stratoform /srv/stratoform /srv/stratoform/data
sudo install -d /etc/stratoform
sudo install -m 0644 deploy/stratoform.env.example /etc/stratoform/stratoform.env

cmake --preset release && cmake --build --preset release
sudo cmake --install build/release --prefix /opt/stratoform

sudo install -m 0644 deploy/systemd/stratoform-*.service /etc/systemd/system/
sudo systemctl daemon-reload
sudo systemctl enable --now stratoform-l2 stratoform-l3 stratoform-mrms stratoform-models stratoform-feeds
```

`stratoform-mrms.service` and `stratoform-models.service` only apply when
those targets were built (they need ecCodes). The units run with `WorkingDirectory=/srv/stratoform`; the
Level III daemon reads and writes `level3_config.json` relative to it.
`level3_config.example.json` shows that file's format.

`stratoform-feeds.service` needs the Python packages in
`feeds/requirements.txt` (on Debian/Ubuntu: `python3-gdal python3-numpy
python3-netcdf4 python3-shapely`).
