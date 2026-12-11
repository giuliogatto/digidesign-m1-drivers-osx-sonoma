# Digidesign Mbox 1 su macOS Sonoma

Driver Core Audio per la Mbox originale del 2001 (USB `0dba:1000`, quella con i preamplificatori Focusrite). È un plugin AudioServerPlugIn: gira nello spazio utente, senza estensione del kernel, che su Sonoma non è più un percorso praticabile.

La scheda si presenta come interfaccia USB di classe vendor, quindi il driver audio di macOS la ignora. I comandi e il formato audio sono gli stessi usati dal driver ALSA nel kernel Linux, dove questa Mbox funziona da anni: stereo 24 bit big-endian, 44.1 e 48 kHz, endpoint isocroni `0x81` (ingresso) e `0x02` (uscita).

## Cosa fa

- Fa comparire **Digidesign Mbox** in Configurazione MIDI Audio, con 2 ingressi e 2 uscite.
- Sample rate 44.1 kHz e 48 kHz.
- In Configurazione MIDI Audio: ingresso Analogico o S/PDIF, clock Interno o S/PDIF.
- Le manopole sul pannello (gain, mix, uscita, mono, 48V) restano analogiche: il driver non le comanda.

## Prima di installare

1. Collega la Mbox. È USB 1.1 e chiede 480 mA: se una porta non la accende, prova un'altra porta o un hub alimentato.
2. Abbassa la manopola di uscita.
3. Controlla che il Mac la veda e che il firmware non sia quello rumoroso:

```sh
make
./build/mboxctl info
```

Il firmware precedente a **0.22** è noto, sul driver Linux, per rumore bianco a scatti. L'aggiornamento è quello storico di Avid e si applica con i driver originali su un Mac vecchio. `mboxctl info` stampa la versione letta dalla scheda.

Prova l'audio senza installare il driver di sistema:

```sh
./build/mboxctl play --seconds 3
./build/mboxctl meter --seconds 5
```

`play` manda una sinusoide a 440 Hz, circa -12 dBFS. `meter` stampa il picco degli ingressi: alza il gain e parla nel microfono, il numero deve salire.

## Installazione

Per tutti gli utenti del Mac:

```sh
sudo ./scripts/install.sh
```

Solo per l'utente corrente:

```sh
./scripts/install-user.sh
```

Poi apri Configurazione MIDI Audio e scegli **Digidesign Mbox** come ingresso e uscita. Logic, Ableton e gli altri programmi la vedono come una scheda stereo. Il buffer si imposta tra 128 e 2048 frame; 512 è il valore iniziale. La latenza dichiarata è circa 50 ms: è il margine dello stream USB gestito fuori dal kernel.

Per toglierlo:

```sh
./scripts/uninstall.sh
```

I log stanno in `/tmp/mbox1.log` e in Console, messaggio che inizia con `mbox1:`.

## Limiti

- Solo la Mbox 1 (`0dba:1000`). Mbox 2 e Mbox 3 usano un altro protocollo.
- Nessuna MIDI: la prima Mbox non ne ha.
- Il clock S/PDIF va usato con il progetto alla stessa frequenza del segnale in ingresso.
- Questo port su macOS è compilato e i calcoli di pacchetti, formato e buffer sono coperti da test. L'audio sulla scheda vera si verifica con `mboxctl` e poi dal driver installato: lo scheduling USB isocrono va confermato sull'hardware.
