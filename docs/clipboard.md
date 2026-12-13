# Ponte de clipboard

Copiar um trecho (ou um arquivo pequeno) num computador e entregar em outro conectado a outro perfil
Bluetooth do teclado. O teclado não enxerga o clipboard do computador: a origem precisa do agente
(`tools/clip-agent/`), que manda os dados por Raw HID. O destino recebe digitando (sem instalar
nada) ou pelo agente (bytes exatos, arquivos).

Firmware: `src/clip/` (módulo deste repositório), sobre o [`zmk-raw-hid`](https://github.com/zzeneg/zmk-raw-hid)
fixado no commit compatível com o ZMK v0.3 (`config/west.yml`). Só o central (metade direita) tem o
Raw HID: `build.yaml` compila `crosses_right raw_hid_adapter`.

## Como usar

As teclas ficam no layer **Func**, que vale para uma tecla: aperte Func (`&sl FUNC`, linha de baixo da
mão esquerda) e depois a tecla clip. À direita, na coluna ao lado da de fora: clip pull (linha de cima),
clip b64 (home row), clip type (linha de baixo). clip clear fica na posição do próprio Func (Func duas
vezes: um toque acidental só apaga o buffer, nunca envia) e clip send no polegar esquerdo externo.

1. **No computador A**, copie normalmente (⌘C).
2. Aperte Func e **clip pull**. O teclado pede o conteúdo; o agente de A responde com o clipboard e o
   teclado guarda tudo num buffer em RAM. Espere a notificação "clipboard no teclado" do agente antes de
   trocar de perfil.
3. Troque para o computador B (`&bt BT_SEL n` no layer Func).
4. No B, escolha como entregar:
   - **clip b64** — recomendado. Com um terminal em foco, o teclado digita `base64 -D | pbcopy`, Enter,
     o conteúdo em base64 (linhas de 76 colunas), Enter e Ctrl+D. Os bytes exatos vão para o clipboard
     do B; depois é só ⌘V. O alfabeto do base64 não tem teclas mortas e o editor não interfere. O B não
     precisa de nada instalado. **Caps Lock do B desligado**: ele inverte maiúsculas e minúsculas e o
     base64 sai errado (o `base64 -D` falha ou entrega lixo).

     O prefixo supõe um shell POSIX (zsh, bash, sh). No nushell (ou fish) o pipe com a entrada do
     terminal não se comporta igual: rode `zsh`/`sh` antes, ou troque o prefixo por um que funciona em
     qualquer shell, como `CONFIG_ZMK_CLIP_B64_PREFIX="sh -c 'base64 -D | pbcopy'"`.
   - **clip type** — digita o texto direto onde estiver o cursor. Só ASCII: cada caractere fora do ASCII
     vira `?`. Editores com auto-indent/auto-pairs (LazyVim, VS Code) reinterpretam o que chega; no Vim
     use `:set paste` antes. Com `CONFIG_ZMK_CLIP_US_INTL_DEAD_KEYS` (padrão), cada `' " ` ~ ^` vai
     seguido de espaço, para o layout US Internacional; em US puro isso sobra um espaço depois deles
     (desligue a opção).
   - **clip send** (Func e o polegar esquerdo externo) — manda o buffer ao agente do B, que põe texto no clipboard
     (`pbcopy`) ou grava arquivo em `~/Downloads`. Exige o agente no B.
5. O buffer é apagado depois de digitar ou enviar. **clip clear** (Func duas vezes)
   apaga na hora.

Qualquer tecla clip apertada enquanto o teclado digita ou envia **só interrompe** (nada mais acontece);
o buffer fica até o timeout. Com o buffer vazio, b64/type/send não fazem nada.

Enquanto houver um modificador segurado no teclado (Shift, Ctrl…) ou um sticky armado (o `&sk LEFT_GUI`
do polegar), a digitação **pausa** e continua quando ele for solto: sem isso, cada caractere sairia como
atalho (⌘+letra). Se nenhum relatório sair por 30 s (`CONFIG_ZMK_CLIP_STALL_TIMEOUT_MS`: Bluetooth caiu
no meio, modificador preso), a digitação é abortada e o buffer apagado.

### Arquivos

```sh
tools/clip-agent/clip_agent.py send-file ~/caminho/arquivo.pdf   # no A, com o daemon rodando
```

O próximo **clip pull** manda o arquivo (nome com até 23 bytes) em vez do clipboard. No B:
**clip send** grava em `~/Downloads/<nome>` (sem sobrescrever), ou **clip b64** com o prefixo trocado
para gravar direto, por exemplo `CONFIG_ZMK_CLIP_B64_PREFIX="base64 -D > ~/Downloads/arquivo"`.

## Limites

| | |
|---|---|
| Tamanho | 32 KB (`CONFIG_ZMK_CLIP_BUFFER_SIZE`). O agente recusa antes de enviar; o teclado recusa o que passar. |
| Digitação | 2 relatórios por caractere (apertar, soltar), 1 ms depois de cada um (`CONFIG_ZMK_CLIP_TYPE_DELAY_MS`). Por Bluetooth o ritmo é o da fila de relatórios do ZMK: o teclado espera enquanto ela tem 4 relatórios, para não perder caractere, e o teto vem do intervalo de conexão que o macOS escolhe (estimativa: 150–250 caracteres/s). Pela USB, ~250 caracteres/s. `CONFIG_ZMK_CLIP_MERGE_REPORTS=y` (experimental, desligado) junta a soltura de uma tecla e o aperto da seguinte num relatório só quando os modificadores são iguais e as teclas diferentes: quase o dobro da velocidade, mas algum sistema pode reordenar ou repetir caracteres. |
| Tempo | base64 ocupa +33 %: 4 KB ≈ 5.500 caracteres ≈ 20–40 s; 32 KB ≈ 44.000 caracteres ≈ 3–5 min (eram ~7 min com os 5 ms por relatório da primeira versão). |
| Relay (clip send) e pull | 55 bytes de dados por relatório de 60; poucos KB/s. 32 KB em alguns segundos. |
| Layout do destino | US ou US Internacional. Caps Lock ligado no destino inverte as letras (e estraga o base64): desligue antes. |

Para arquivos maiores, ou quando os computadores se enxergam na rede, AirDrop, LocalSend, Taildrop
ou `scp` são melhores.

## Segurança

- O teclado **só aceita dados do computador enquanto um clip pull apertado no teclado está pendente**:
  o início tem que chegar até 10 s depois do pull (`CONFIG_ZMK_CLIP_PULL_WINDOW_MS`) e cada bloco até
  10 s depois do anterior. Qualquer outra coisa é ignorada; transferência com erro (ordem, tamanho,
  CRC) é descartada e o teclado responde NACK. Um computador não consegue mandar o teclado digitar no
  outro.
- Nada é digitado sem uma tecla física.
- O buffer fica **só em RAM**: apagado depois de digitar/enviar, 5 min depois de preenchido
  (`CONFIG_ZMK_CLIP_CLEAR_TIMEOUT_MS`), quando a digitação trava (acima) e quando o teclado entra em
  sono.
- O pedido (pull) e o relay vão para o perfil Bluetooth **ativo** e também pela USB, se o cabo estiver
  num computador. Com cabo num computador e Bluetooth em outro, os dois agentes recebem: o teclado aceita
  só o primeiro que responder ao pull; um relay chega aos dois.
- O agente lê o clipboard sempre que o teclado pede. Quem tem o teclado em mãos consegue puxar o
  clipboard do computador ativo.

### Máquina do trabalho

Um agente que lê o clipboard e manda para um dispositivo externo pode ser bloqueado ou sinalizado pelo
EDR/DLP corporativo, e copiar código da empresa para fora pode violar a política de segurança. O risco
foi aceito; confira a política antes de instalar o agente numa máquina corporativa. Sem agente lá, a
máquina do trabalho ainda pode ser **destino** por clip b64/clip type (o teclado só digita).

## Instalação

### Firmware

1. Grave o firmware novo nas duas metades (a esquerda não muda, mas mantenha as duas na mesma versão).
2. **Pareie de novo os 4 perfis Bluetooth.** O Raw HID acrescenta um serviço HID e o macOS guarda o
   descritor antigo: em cada computador, esqueça o teclado (Ajustes do Sistema → Bluetooth → ⓘ →
   Esquecer), apague o perfil no teclado (`&bt BT_CLR` com o perfil selecionado) e pareie de novo.
   Vale também quando o tamanho do relatório muda (`CONFIG_RAW_HID_REPORT_SIZE`, de 32 para 60 na
   versão 2 do protocolo): sem parear de novo, o macOS continua com relatórios do tamanho antigo.

### Agente (macOS)

```sh
cd tools/clip-agent
python3 -m venv .venv && .venv/bin/pip install -r requirements.txt
.venv/bin/python clip_agent.py list      # deve listar o teclado (usage page 0xFF60)
.venv/bin/python clip_agent.py daemon    # teste em primeiro plano
```

O agente só usa dispositivos Raw HID cujo nome de produto contém `Crosses` (o teclado se chama
`Crosses 36`): outro teclado QMK/VIA/ZMK conectado usa a mesma usage page. Com outro nome, passe
`--product "<parte do nome>"` ao `daemon` e ao `list` (`--product ""` aceita qualquer um); o `list` mostra
também os que o filtro ignorou.

Para rodar no login, preencha o modelo `local.clip-agent.plist`:

```sh
sed -e "s|__PYTHON__|$PWD/.venv/bin/python|" -e "s|__AGENT__|$PWD/clip_agent.py|" -e "s|__HOME__|$HOME|" \
    local.clip-agent.plist > ~/Library/LaunchAgents/local.clip-agent.plist
launchctl bootstrap gui/$(id -u) ~/Library/LaunchAgents/local.clip-agent.plist
tail -f ~/Library/Logs/clip-agent.log
```

Se o macOS pedir, libere o Python em Ajustes do Sistema → Privacidade e Segurança → Monitoramento de
Entrada.

## Opções

No `boards/shields/crosses/crosses_right.conf` (só o central tem a ponte; no `config/crosses.conf`, que
vale também para a metade esquerda, essas opções não existem lá):

| Opção | Padrão | |
|---|---|---|
| `CONFIG_ZMK_CLIP_BUFFER_SIZE` | 32768 | Tamanho do buffer, em bytes. |
| `CONFIG_ZMK_CLIP_PULL_WINDOW_MS` | 10000 | Janela do pull: até o BEGIN e entre mensagens; também a espera do SEND_ACK do relay. |
| `CONFIG_ZMK_CLIP_CLEAR_TIMEOUT_MS` | 300000 | Apaga o buffer esse tempo depois de preenchido. |
| `CONFIG_ZMK_CLIP_STALL_TIMEOUT_MS` | 30000 | Aborta a digitação (e apaga o buffer) sem relatório saindo por esse tempo. |
| `CONFIG_ZMK_CLIP_TYPE_DELAY_MS` | 1 | Pausa depois de cada relatório da digitação. |
| `CONFIG_ZMK_CLIP_MERGE_REPORTS` | n | Experimental: um relatório por caractere (Limites). |
| `CONFIG_ZMK_CLIP_RELAY_CHUNK_DELAY_MS` | 2 | Pausa depois de cada relatório Raw HID (blocos do relay, mensagens de controle). |
| `CONFIG_ZMK_CLIP_RELAY_WINDOW` | 16 | Blocos do relay além do último confirmado pelo agente. |
| `CONFIG_ZMK_CLIP_B64_PREFIX` | `base64 -D \| pbcopy` | Comando digitado antes do base64. |
| `CONFIG_ZMK_CLIP_US_INTL_DEAD_KEYS` | y | Espaço depois das teclas mortas do US Internacional. |
| `CONFIG_ZMK_CLIP_TX_STACK_SIZE` | 2048 | Pilha da fila que envia os relatórios e roda o relay. |
| `CONFIG_RAW_HID_REPORT_SIZE` | 60 | Do `zmk-raw-hid` (padrão dele: 32); 60 no `crosses_right.conf`. De 32 a 62. |

## Protocolo

Versão 2. Cada mensagem é um relatório Raw HID de `CONFIG_RAW_HID_REPORT_SIZE` bytes (60 na metade
direita, `crosses_right.conf`; o firmware aceita de 32 a 62, porque o relatório tem que caber numa
notificação com ATT MTU 65), usage page `0xFF60`, usage `0x61`. O agente aprende o tamanho pelo
PULL_REQUEST e pelo tamanho dos relatórios que lê, e escreve relatórios desse tamanho; um PULL_REQUEST de
outra versão é recusado com aviso (atualize o agente ou o firmware). Byte 0 = comando;
inteiros em little endian; bytes que sobram são zero. `tag` identifica uma transferência (quem inicia
escolhe; as respostas repetem). CRC = CRC-32 IEEE do conteúdo inteiro (igual a `zlib.crc32`).

Teclado → computador:

| Cmd | Nome | Campos |
|---|---|---|
| `C1` | PULL_REQUEST | [1] versão (2), [2..5] tamanho máximo, [6] tamanho do relatório |
| `C2` | ACK | [1] tag, [2..5] tamanho recebido |
| `C3` | NACK | [1] tag, [2] motivo, [3..4] seq esperada |
| `C4` | SEND_BEGIN | igual a BEGIN, mais [31] janela do relay (blocos) |
| `C5` | SEND_CHUNK | igual a CHUNK |
| `C6` | SEND_END | igual a END |

Computador → teclado:

| Cmd | Nome | Campos |
|---|---|---|
| `D1` | BEGIN | [1] tag, [2] tipo (0 texto, 1 arquivo), [3..6] tamanho total, [7] tamanho do nome (≤ 23), [8..30] nome |
| `D2` | CHUNK | [1] tag, [2..3] seq (a partir de 0), [4] tamanho (1 a relatório − 5: 1–55), [5..] dados |
| `D3` | END | [1] tag, [2..5] CRC |
| `D4` | SEND_ACK | [1] tag |
| `D5` | SEND_NACK | [1] tag, [2] motivo |
| `D6` | SEND_WINDOW | [1] tag, [2..3] próxima seq esperada |

Motivos de NACK: 1 tempo esgotado, 2 maior que o buffer, 3 seq fora de ordem, 4 tamanho errado,
5 CRC, 6 vazio, 7 mensagem inválida.

**Pull:** teclado `PULL_REQUEST` → agente `BEGIN`, `CHUNK`…, `END` → teclado `ACK` (dados no buffer) ou
`NACK` (descartado). BEGIN fora de um pull pendente é ignorado; depois do primeiro BEGIN aceito, mensagens
com outro tag são ignoradas.

**Relay:** teclado `SEND_BEGIN`, `SEND_CHUNK`…, `SEND_END` → agente `SEND_ACK` (entregue; o teclado apaga
o buffer) ou `SEND_NACK` (o teclado tenta a transferência inteira mais uma vez). Os blocos seguem
go-back-N: o teclado manda até a janela (`CONFIG_ZMK_CLIP_RELAY_WINDOW`, 16, informada no SEND_BEGIN)
além da última seq confirmada, com `CONFIG_ZMK_CLIP_RELAY_CHUNK_DELAY_MS` (2 ms) entre eles, e espera um
`SEND_WINDOW` com a próxima seq que o agente espera. O agente manda `SEND_WINDOW` a cada janela recebida em
ordem e no último bloco; ao ver um buraco na seq, manda na hora (uma vez) com a seq que falta, e o teclado
volta para ela; se o teclado reenviar uma seq que ele já tem, manda de novo (o teclado perdeu o anterior).
Blocos fora de ordem são descartados. Sem `SEND_WINDOW` em 1,5 s, o teclado reenvia a partir da última seq
confirmada (e o SEND_BEGIN, se nada foi confirmado); desiste depois de 3 esperas seguidas sem resposta. Um
bloco perdido custa voltar a ele, não a transferência inteira. Sem `SEND_ACK`/`SEND_NACK` em 10 s depois
do `SEND_END`, ou se o relay desiste, o buffer fica até o timeout. Um relay acima do limite do agente
recebe `SEND_NACK` (motivo 2) logo no SEND_BEGIN.
