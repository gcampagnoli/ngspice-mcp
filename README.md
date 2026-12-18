# ngspice-mcp

Server [MCP](https://modelcontextprotocol.io) (stdio) che esegue simulazioni SPICE con
l'[ngspice](https://ngspice.sourceforge.io/) installato sulla macchina. Pensato per essere
esposto ai client remoti tramite [mcp-proxy-server](https://github.com/gcampagnoli/mcp-proxy-server),
funziona con qualsiasi client MCP (Claude Desktop, Claude Code, ...).

Ogni simulazione lancia `ngspice -b` in un processo separato, in una cartella temporanea,
con un timeout: un netlist che va in crash o non converge non blocca il server. I risultati
vengono letti dal rawfile (binario o ASCII) e restituiti come JSON.

## Tool

- **`ngspice_info`** – versione di ngspice, cartelle utilizzabili da `simulate_file`, limiti.
- **`simulate`** `{netlist, files?, vectors?, max_points?, complex_format?, precision?, timeout_s?, log?}` –
  esegue il netlist passato come testo. La prima riga è il titolo; servono le analisi
  (`.op`, `.tran`, `.ac`, `.dc`, `.noise`, ...) e, se utili, le `.meas`; `.end` viene aggiunto
  se manca. `files` contiene file aggiuntivi (modelli, sottocircuiti, dati PWL) scritti accanto
  al netlist: `{"models/opamp.lib": "..."}` per `.include models/opamp.lib`.
- **`simulate_file`** `{path, save_raw?, ...}` – esegue un netlist già presente sul server,
  ad esempio caricato con `proxy__upload` (che restituisce il percorso assoluto). Gira nella
  cartella del file, quindi gli `.include` relativi funzionano; con `save_raw` i risultati a
  piena risoluzione restano in `NOME.raw` accanto al netlist, da scaricare con `proxy__download`.

Opzioni comuni:

| Opzione          | Default | Significato |
|------------------|---------|-------------|
| `vectors`        | tutti   | vettori da restituire: `"out"`, `"v(out)"`, `"i(v1)"`, `"v1#branch"`; la scala (tempo, frequenza, sweep) c'è sempre |
| `max_points`     | 500     | punti per vettore, decimati in modo uniforme (primo e ultimo inclusi); `min`, `max` e `last` sono calcolati su tutti i punti |
| `complex_format` | `db`    | risultati complessi (AC, noise): `db` (dB + fase in gradi), `magphase`, `reim` |
| `precision`      | 6       | cifre significative |
| `timeout_s`      | 60      | secondi prima di terminare ngspice (massimo `--max-timeout`) |
| `log`            | `auto`  | output di ngspice: `auto` (la coda, solo se qualcosa è andato storto), `full`, `none` |

Il risultato contiene `plots` (una per analisi: nome, punti, vettori), `measurements` (risultati
delle `.meas` e righe `nome = valore`), `errors` e `warnings` dall'output di ngspice.

Un netlist con un blocco `.control` esegue quel blocco al posto delle analisi `.tran`/`.ac`...:
i rawfile che scrive nella cartella di lavoro (`write risultati.raw`) vengono letti e restituiti.
Gli altri file che scrive (`wrdata ../csv/raw/ch1.txt`, `write`, redirezioni `>`) compaiono in
`written_files`; le loro cartelle vengono create se mancano (sempre dentro le cartelle permesse).

## Compilazione

Servono un compilatore C++17, CMake ≥ 3.20 e un sistema POSIX (Linux, BSD, macOS, Cygwin);
`nlohmann_json` viene scaricato, oppure preso dal sistema con `-DNGSPICE_MCP_USE_SYSTEM_DEPS=ON`.
A runtime serve `ngspice` nel `PATH` (o indicato con `--ngspice`).

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure   # usa Python 3; prova anche ngspice reale se installato
sudo cmake --install build
```

Su Gentoo c'è l'ebuild `sci-electronics/ngspice-mcp` nell'overlay
[gentoo-mcp-lab](https://github.com/gcampagnoli/gentoo-mcp-lab).

## Opzioni

```
ngspice-mcp [--ngspice PATH] [--root DIR]... [--include-dir DIR]...
            [--timeout S] [--max-timeout S] [--max-points N] [--allow-unsafe]
```

| Opzione           | Significato |
|-------------------|-------------|
| `--ngspice PATH`  | eseguibile di ngspice (default `ngspice` dal `PATH`, o `$NGSPICE_MCP_NGSPICE`) |
| `--root DIR`      | cartella i cui netlist `simulate_file` può eseguire, e da cui possono leggere (ripetibile); i percorsi relativi di `simulate_file` sono relativi a una radice |
| `--proxy-config FILE` | `mcp-proxy-server.json`: anche il suo `upload_dir` (la cartella condivisa del proxy) è una radice; il file viene riletto a ogni chiamata, quindi segue i cambi di configurazione del proxy. Senza radici `simulate_file` è disabilitato |
| `--include-dir DIR` | cartella aggiuntiva da cui i netlist possono leggere (`.include`, `.lib`, `file=`), ad esempio una libreria di modelli |
| `--timeout S`     | timeout di default (60 s) |
| `--max-timeout S` | timeout massimo richiedibile da un client (600 s) |
| `--max-points N`  | punti per vettore di default (500) |
| `--allow-unsafe`  | disattiva i controlli sui netlist: solo con client fidati |

Alla chiusura (`SIGINT`, `SIGTERM`, `SIGHUP`, o stdin chiuso tra due richieste) il server termina
l'ngspice in corso, rimuove la cartella temporanea ed esce (codice 128 + segnale). mcp-proxy-server lo
chiude così: prima lo stdin, poi `SIGTERM`.

## Sicurezza

I netlist arrivano dai client, anche remoti, e ngspice dai blocchi `.control` può leggere e
scrivere file ed eseguire comandi. Senza `--allow-unsafe` il server rifiuta:

- i comandi di controllo che eseguono programmi o caricano codice (`shell`, `cd`, `edit`,
  `codemodel`, `osdi`, `rspice`, ...) e `set unixcom`;
- percorsi (`.include`, `.lib`, `file=`, `source`, `load`, `write`, `wrdata`, redirezioni `>`,
  `set sourcepath`, ...) che escono dalla cartella del netlist e dalle cartelle `--root` /
  `--include-dir`, compresi `~` e `..`.

ngspice gira senza `.spiceinit` (`-n`) e senza `DISPLAY`. È un filtro, non una sandbox: fate
girare il server con un utente senza privilegi quando possibile.

## Con mcp-proxy-server

L'installazione aggiunge il servizio `ngspice` a mcp-proxy-server
(`/etc/mcp-proxy-server/mcp-available.d/ngspice.json`, generato da
[etc/ngspice.json.in](etc/ngspice.json.in) con il percorso dell'eseguibile installato):

```json
{
  "mcpServers": {
    "ngspice": {
      "command": "/usr/bin/ngspice-mcp",
      "args": ["--proxy-config", "/etc/mcp-proxy-server/mcp-proxy-server.json"]
    }
  }
}
```

La radice è quindi la cartella condivisa del proxy (`upload_dir`, default `/srv/mcp/files`),
la stessa di `proxy__upload`/`proxy__files` e del servizio `filesystem`: `simulate_file` accetta
`rc.cir` o `progetto/sim/ch1.cir`, e i deck possono includere `../lib/…`. Altre cartelle si
aggiungono con `--root` o `--include-dir` nel file del servizio.
La cartella di configurazione si cambia con `-DNGSPICE_MCP_PROXY_CONFDIR=…`;
`-DNGSPICE_MCP_PROXY_SERVICE=OFF` non installa il servizio.
Per abilitarlo:

```sh
mcp-proxy-services enable ngspice
```

I client vedono i tool come `ngspice__simulate`, `ngspice__simulate_file`, `ngspice__ngspice_info`.
Per un progetto con più file: `proxy__upload` dei file nella cartella del client,
`ngspice__simulate_file` con il percorso restituito (e `save_raw`), `proxy__download` del `.raw`.

## Con un client locale

```json
{
  "mcpServers": {
    "ngspice": { "command": "ngspice-mcp", "args": ["--root", "/home/me/spice"] }
  }
}
```

## Licenza

AGPL-3.0-or-later, vedi [LICENSE](LICENSE). ngspice è un progetto separato con la propria licenza.
