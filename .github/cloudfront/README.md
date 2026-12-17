# SDK documentation root

The documentation workflow uploads versioned HTML to S3. It does not deploy
CloudFront functions. Serving the SDK index at the root would resolve its
relative asset links outside the version directory.

Publish `docs-root.js` as a CloudFront Function (JavaScript runtime 2.0)
and associate it with the viewer request event on the cache behavior that
handles `/` for `docs.dev.infuse-iot.com`. If a viewer request handler is
already associated, integrate the root check into it and preserve its existing
access checks. Do not replace it. Check for other domains on the distribution
before applying this domain-specific redirect.

After CloudFront finishes deploying and the main branch docs have published,
verify with GET requests:

```sh
curl -fsSL --max-redirs 1 -o /dev/null -w '%{http_code} %{num_redirects} %{url_effective}\n' https://docs.dev.infuse-iot.com/
curl -fsS https://docs.dev.infuse-iot.com/latest/index.html | grep -F 'href="https://www.embeint.com/">Embeint Homepage'
curl -fsSL --max-redirs 0 -o /dev/null -w '%{http_code} %{num_redirects}\n' https://www.embeint.com/
```

Expect one redirect to the SDK index with status 200, a matching homepage
link, and a homepage response of 200 with zero redirects.
