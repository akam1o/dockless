# Building images

Use Docker's [Buildx plugin](usage.md#docker-plugins) with the `dockless` context and its
default `docker` driver. The built-in builder supports a subset of BuildKit. In CI,
skip any step that creates a `docker-container` builder. That driver needs a separate
BuildKit daemon and nested runc, which dockless cannot run.

If you disabled BuildKit or Bake for an earlier version of dockless, run
`unset DOCKER_BUILDKIT COMPOSE_BAKE` and remove those settings from your shell configuration.

```sh
docker build -t app .
docker buildx build --platform linux/arm64,linux/amd64,linux/386 -t app .
docker buildx bake
docker compose build
```

Builds default to `linux/arm64`. On the first build, dockless pulls a digest-pinned
version of Docker's official `docker/dockerfile:1` frontend. It runs on arm64 and
translates the Dockerfile into a BuildKit LLB graph. The solver builds each platform
separately and updates the local tag once all platforms succeed. [FEXCore](x86.md)
runs amd64 and 386 commands.

Buildx connects over `POST /grpc` and `POST /session`. Since dockless 0.5.0, use
`docker build` or `docker buildx build` in place of `dockless build` and the
classic `POST /build` endpoint. `POST /build/prune` remains available.

## Dockerfiles

You can use local and named contexts, multi-stage builds, build arguments, cache mounts,
file secrets, extra hosts and `--ulimit`.
`COPY` supports wildcards, `--chown`, `--chmod`, `--exclude` and `--parents`. Named owners
are resolved from the build stage's user and group files.
`COPY --from` reads selected entries from the [source layer index](storage.md#containers-and-build-stages).
`COPY` resolves symbolic links as BuildKit does. It follows links in the source and destination
paths within each root, so an absolute target starts at that root. It also follows a source path
that is itself a link, while links inside a copied directory stay links.

Predefined proxy arguments such as `HTTP_PROXY` and `NO_PROXY` are passed to `RUN` in
both upper and lower case. Changing these arguments alone preserves the build cache.

Buildx `--shm-size` and Dockerfile `RUN --mount=type=tmpfs,target=/work,size=64m`
use a temporary host directory for each `RUN`. The limit counts the logical sizes of named
regular files across the mount. Deleted files still open and sparse files can therefore
differ from Linux tmpfs accounting. The host filesystem may store data on disk.

## Build contexts and SSH

Git contexts use the Mac's `/usr/bin/git`. Tags, branches and subdirectories work.
HTTPS contexts can use session authentication. SSH contexts require a client-provided
agent and known host keys. Recursive submodules use anonymous HTTPS and the commits pinned
by the parent repository. Git redirects and private submodule authentication are unsupported.

Use `docker buildx build --ssh default .` with `RUN --mount=type=ssh,required=true …`
to expose an SSH agent for one step. Only forward an agent to a build you trust.
The socket and its connections close at the end of the step. No host key files are copied
into the image.

For OCI layout contexts, use `--build-context base=oci-layout://layout@sha256:…`
with a manifest or image index digest. Buildx serves the blobs over the build session.

## Checks and source policies

Use `docker buildx build --check .` or `--call=outline` for Dockerfile checks and inspection.
Buildx can evaluate source policies over the session, including HTTP sources and registry
image configuration. Source rewrites, source signature checks and network proxy
policies are unsupported.

## Exporting files and images

To export the final filesystem to the client,
use `docker buildx build -o type=local,dest=out .` or
`docker buildx build -o type=tar,dest=out.tar .`. The tar contains the files of the final stage.
Multi-platform outputs have one directory per target, such as `linux_arm64/`, `linux_amd64/` and `linux_386/`.
Merging platforms with `platform-split=false` is unsupported.

Use `docker buildx build -o type=oci,dest=image.tar .` for an OCI image archive or
`docker buildx build --push -t localhost:5000/app:dev .` to publish an image.
Use `-o type=oci,tar=false,dest=layout` for an OCI layout directory.
For a single-platform Docker image archive, use
`docker buildx build -t app:dev -o type=docker,dest=image.tar .`.
The tag goes into the archive. Use `--load` to put an image in the local store.
Image exports preserve layer boundaries and diff IDs for newly pulled and built layers.
A base stored before tar metadata was recorded may be combined into a single layer.
Recompression can change registry blob digests. See [storage](storage.md).

Registry uploads use HTTP on loopback and HTTPS elsewhere. Buildx supplies Basic credentials
or fetches a Bearer token through the build session. Token endpoints must share the registry
origin, with an exception for Docker Hub's authentication service. Upload redirects and custom
frontends are unsupported.

## Image times

As with Docker Engine, a built image records when it was built. The config's `created`
and each history entry's time come from the build, and `docker image ls`,
`docker image inspect` and `docker image history` show them. Each layer keeps the time
it was made: a step served from the local build cache keeps its cached layer's time, so a
rebuild served entirely from the cache produces the same image with the same time.
`--no-cache` or a changed step gives the steps it reruns new times. A layer restored from
a registry, local or inline cache keeps the time the cache records for it, and an exported
cache records each layer's time, as BuildKit's does.
A step that changes no files adds an empty layer, as BuildKit does. A build that only changes metadata,
such as `ENV` or `LABEL`, takes the base image's last history time, as BuildKit does.
A raw LLB build, with no frontend, gets BuildKit's default image config with a history
entry for each layer.

A local source takes only the paths the frontend lists for it (a Dockerfile's `COPY` and
`ADD` sources), and a `COPY` step's cache key is the content of what it copies. A change
elsewhere in the context, or to another copied file, keeps the step in the cache.
`COPY` keeps the modification times the client sends for the context's files, to the second
(a layer's tar headers carry whole seconds).

Set `SOURCE_DATE_EPOCH` with `--build-arg SOURCE_DATE_EPOCH=$(git log -1 --format=%ct)`,
or `source-date-epoch` on an image output, to clamp the image time and the times of new
history entries. History entries from the base image keep their times. With
`rewrite-timestamp=true` on the output, the files in the build's own layers that are newer
than the epoch get it as their time. The base image's layers are left as they are,
and an unchanged build gives the same image again. Each output uses its own
`source-date-epoch` if it sets one; an empty value turns off the epoch the Dockerfile set.

## Provenance and software bills of materials

Registry pushes and OCI archives support `--annotation` on the index, manifests and
per-platform manifest descriptors. Buildx requests minimal provenance by default.
The exporter attaches an unsigned in-toto statement to each platform manifest.
Use `--provenance=false` to omit these statements or
`BUILDX_NO_DEFAULT_OCI_ARTIFACT=true` for the older attestation manifest format.
The local image store retains the image filesystem and configuration only.

Use `--provenance=mode=max` with a registry or OCI exporter to include SLSA v1
provenance for a Dockerfile build. The statement includes the LLB operations,
build arguments, labels, source URLs, resolved materials and secret or SSH IDs.
Treat it as public when pushing. Keep credentials out of build arguments,
Dockerfile commands and URLs. Pass secret values through `--secret`.
Build history continues to store minimal provenance.
Max mode requires registry-resolvable base images.

Use `--sbom=true` with a registry or OCI output to scan the final filesystem
of each image with `docker/buildkit-syft-scanner:stable-1`. To select a different
BuildKit-compatible scanner, pass `--sbom=generator=IMAGE`. The scanner runs
in a Linux guest with a read-only copy of the final filesystem. Only use a
scanner you trust with the image contents. The exporter attaches SPDX statements
to the image alongside any provenance. Scanning extra stages and contexts is
unsupported.

## Sharing the build cache

Use `--cache-to=type=inline` or `--build-arg BUILDKIT_INLINE_CACHE=1` to embed cache
records in the image config. Inline cache covers only layers in the final image.
To reuse it on another dockless worker, push the image and import its registry tag.

```sh
docker buildx build --cache-to=type=inline --push -t localhost:5000/app:latest .
docker buildx build --cache-from=type=registry,ref=localhost:5000/app:latest .
```

For a separate cache, use a local directory outside the context or an OCI registry tag.

```sh
docker buildx build --cache-to=type=local,dest=../app-cache .
docker buildx build --cache-from=type=local,src=../app-cache .
docker buildx build --cache-to=type=registry,ref=localhost:5000/app:cache,mode=max .
docker buildx build --cache-from=type=registry,ref=localhost:5000/app:cache .
```

The cache uses gzip layers and the BuildKit cache configuration format with dockless
operation keys. Reuse is tested between dockless workers. Import only trusted caches.
The default mode exports layers in the final image. For separate caches, `mode=max`
also publishes intermediate steps, which can include files omitted from the final image.
Cache mounts are excluded.
Re-pull older base images missing tar metadata before exporting. Registry cache imports
can use the Buildx session for authentication. If a cache index is unavailable, for
example on the first build, Buildx shows a warning and the build continues.

## Inspecting and pruning the cache

`docker buildx du` counts stored layer data and tar metadata once per diff ID.
It excludes cache mounts and does not track last use.
`docker buildx prune -f` keeps snapshots shared with stored images. Add `--all`
to remove the remaining build cache entries. Prune filters are unsupported.
A build stores only the image it exports, through nested frontends too: the frontend's
intermediate results are not kept as untagged images, so removing the image and pruning
the cache frees its layers. An output that changes the build's image, with
`rewrite-timestamp=true` or an epoch of its own, stores only its image too: the build's image
and the ones made on the way are held until the outputs are made, then removed, unless one
was already stored, another build under way holds it or a reference names it.

## History and logs

Use `docker buildx history ls`, `inspect`, `export` and `rm` to manage build records.
History includes naming fields, timing, status, step counts and output digests.
For successful image builds, Buildx can read an unsigned SLSA v0.2 predicate per platform
with `--metadata-file`. It records the frontend, platform and build times. The materials list
and build arguments are omitted. History omits console logs and traces.

Use `--progress=plain` to see Dockerfile loading, named LLB operations, stdout and stderr
from RUN commands, and export progress. A stalled client can lose log output once the
pending log buffer reaches 4 MiB.
