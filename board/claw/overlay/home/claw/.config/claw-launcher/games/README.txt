Add native Linux ports to pc.games.txt in this directory. Install the
game yourself, make its launcher executable and use artwork you may use.

collection: PC
shortname: pc

game: Example Port
launch: /home/claw/Games/example/start.sh
workdir: /home/claw/Games/example
assets.boxfront: cards/example.avif

Save the card beside the catalog under cards/example.avif. Relative
artwork and workdir paths resolve from this directory. The default
workdir is /home/claw. Repeat the game block for each title and restart
the launcher to reload the catalog. Only use trusted launch commands.
