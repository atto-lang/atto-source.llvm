# micro-ecc 1.1

Unchanged files from <https://github.com/kmackay/micro-ecc>, tag `v1.1`, commit
`24c60e243580c7868f4334a1ba3123481fe1aa48` (BSD 2-clause, see `LICENSE.txt`).
Only `AttoDeploySignatureV1.c` includes them, and it only checks P-256 signatures:
no secret ever passes through this code. Its assembly for small processors is left out.

To check that they are unchanged, compare with a checkout of that tag:

    diff -r --exclude=README.md . PATH/TO/micro-ecc
