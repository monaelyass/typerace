# TypeRace

A multiplayer typing race over TCP. Players join a lobby, the race starts
once at least 3 players are ready, everyone types the same sentence, and
the server broadcasts live progress bars and then the final rankings
(place, WPM, accuracy). After each race everyone goes back to the lobby.

## Build

    make

## Run

1. Start the server (port and sentence file are optional):

       ./server 52000 sentences.txt

2. In three or more other terminals, start a client each:

       ./client localhost 52000 alice
       ./client localhost 52000 bob
       ./client localhost 52000 carol

   To connect from another machine, use the server's hostname instead of
   `localhost` (for example `./client teach.cs.toronto.edu 52000 alice`).

3. Press `r` in each client to get ready. After a 3-second countdown,
   type the sentence. Only the correct next character moves you forward;
   wrong keys count as typos. Press `q` in the lobby to quit, or Ctrl-C
   any time.

### Bot players

Add a typing speed as a 4th argument to get a client that plays itself.
This makes it easy to race with 3+ players on your own:

    ./client localhost 52000 bot1 60
    ./client localhost 52000 bot2 45

If port 52000 is taken (likely on a shared machine like teach.cs), pick
any other port between 1024 and 65535 and use it for every command.

## Files

| File          | What's in it                                           |
|---------------|--------------------------------------------------------|
| protocol.h    | Message types, header layout, payload structs          |
| netutil.c/h   | write_all, read_all, send_msg, partial-message buffer  |
| server.c      | select() loop, lobby and race state, broadcasting      |
| client.c      | select() over keyboard and socket, raw terminal, bots  |
| sentences.txt | One race sentence per line                             |

## Citation

Parts of this code were written with the help of Claude (Anthropic,
claude.ai) and then reviewed, tested and edited by our group. Each file
notes this at the top.
