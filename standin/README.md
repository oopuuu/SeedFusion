# standin

A small module SeedSwap adds to a game's code when the game asks for system services its host (or, on HOME,
the donor whose signature it carries) is not allowed to open. Without it the console refuses the service and
the game usually closes. With it, the game gets an empty reply instead: what it wanted the service for doesn't
work, but the game keeps running. Services every game needs (graphics, input, files, audio and the like) are
never answered this way.

It goes in as `SD:/kaihen/contents/<title>/exefs/subsdkN` (kaiHEN gives it the next free module slot), only
for 64-bit games that need it, with the host's list of allowed services written into it. SeedSwap takes it out
again when the game leaves the host or the HOME entry is removed. `standin.seedswap` beside it says who put it
there.

It comes from the service stand-in in Olmectron's kaiHEN fork for nx2-flow
(`github.com/Olmectron/kaihen`, `standin/`, GPL-2.0), without the parts that serve saves from the SD card.
It needs only official kaiHEN 20261201.1 or newer.

Build: `bash standin/build.sh` in `seedswap/`, with Docker and the ounce-devkit image. It downloads libkaihen
from kaiHEN's 20261201.1 release and checks it. SeedSwap's build includes the `standin.nso` it makes.
