# Http Proxy

Shared Squid forward proxy: gives containers and other hosts on the
internal networks a single egress point (e.g. T12/T15 can set
`http_proxy=http://<this-host>:3128` to reach otherwise blocked sites).

## Run

```
docker compose up -d
```

## Test

```
curl -x http://localhost:3128 -I https://google.com
docker logs http-proxy --tail 20   # access log on stdout
```

## Use

```
export http_proxy=http://<this-host>:3128
export https_proxy=$http_proxy
```

## Scope

- Clients: RFC1918 + ULA sources only (`acl localnet`); everything else
  is denied.
- Destinations: ports 80/443 only; CONNECT is limited to 443; the proxy
  cannot reach the host's own loopback services (`to_localhost`).
- Pure relay: no response caching; upstreams fail after a 30s connect /
  5m read timeout.
- Other containers can use `http://squid-proxy:3128` when sharing a
  compose network.

## Extending

- To allow more destination ports, add them to `Safe_ports` (and
  `SSL_ports` for CONNECT) in `squid.conf`.
- To chain selected traffic through an upstream proxy (e.g. the VPN
  proxy at 10.10.60.21:8090) when direct egress is blocked, un-comment
  the `cache_peer` block at the bottom of `squid.conf`.
