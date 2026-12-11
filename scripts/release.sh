#!/usr/bin/env bash
set -euo pipefail

cd "$(git rev-parse --show-toplevel)"
if [[ "$(git branch --show-current)" != main || -n "$(git status --porcelain)" ]]; then
    echo "Release requires a clean working tree on main." >&2
    exit 1
fi

infra_dir=${FAIRGROUNDS_INFRA_DIR:-$(pwd)/../fairgrounds-infra}
if [[ ! -x "$infra_dir/run" || ! -f "$infra_dir/playbooks/services/deploy_cydraw.yaml" ]]; then
    echo "Set FAIRGROUNDS_INFRA_DIR to a fairgrounds-infra checkout with the CYDraw deploy playbook." >&2
    exit 1
fi

version=$(< FIRMWARE_VERSION)
if [[ ! "$version" =~ ^[1-9][0-9]{0,9}$ ]] || (( version >= 2147483647 )); then
    echo "FIRMWARE_VERSION must be a positive integer below 2147483647." >&2
    exit 1
fi
next=$((version + 1))
tag=v$next
if git show-ref --verify --quiet "refs/tags/$tag"; then
    echo "Tag $tag already exists." >&2
    exit 1
fi

previous=$(git rev-parse HEAD)
printf '%s\n' "$next" > FIRMWARE_VERSION
git add FIRMWARE_VERSION
git commit -m "Release $tag"
git tag "$tag"

image=julianh2o/cydraw
if ! docker build --platform linux/amd64 -f src/server/Dockerfile -t "$image:$tag" -t "$image:latest" .; then
    git tag -d "$tag"
    git reset --keep "$previous"
    exit 1
fi

docker push "$image:$tag"
docker push "$image:latest"
git push --atomic origin main "refs/tags/$tag"
(cd "$infra_dir" && ./run services deploy cydraw)
printf '%s\n' 'curl https://cydraw.bawdyshop.space/version'
