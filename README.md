<div align="center">

# FlowDL

Gerenciador de downloads direto, captura automática no navegador e painel web nativo para consoles PlayStation 5 desbloqueados.

**[Baixar última versão (Releases)](https://github.com/PauloHenriqueJr/ps5-flowdl/releases/latest)** • **[Principais recursos](#principais-recursos)** • **[Compilação](#compilação)**

</div>

## Principais recursos

- **Atalho nativo na aba Mídia do PS5 (`FLWD00001`):** ao iniciar, o FlowDL registra/atualiza automaticamente seu atalho na aba **Mídia** do console com ícone próprio, abrindo o painel em `http://127.0.0.1:8135/`.
- **QR Code offline para celular:** gera o QR Code de `http://<IP-do-PS5>:8135/` direto no painel (sem depender de CDN externa), além do botão **Copiar link** para enviar e acompanhar downloads pelo celular.
- **Até 64 conexões simultâneas com janela deslizante sequencial (2 MB):** usa conexões HTTP/1.1 keep-alive (`libSceHttp` + 121 certificados raiz Mozilla embutidos) e grava **100% sequencialmente do byte 0 ao final**, eliminando travamentos em discos **SSD/HD externos USB/exFAT** e evitando espaço duplicado.
- **Progresso e velocidade em tempo real:** exibe bytes recebidos, velocidade (`MB/s`), ETA e conexões ativas desde o primeiro segundo do download, com pausa, retomada (`FWDLWIN1`) e cancelamento instantâneos.
- **Captura automática de links em páginas HTML:** quando um link abre uma página de hoster em vez de um arquivo direto, o FlowDL faz snapshot da memória do navegador, abre a página na TV para você clicar em *Download*, detecta o link direto real, volta automaticamente ao painel e inicia o download.
- **Suporte opcional a Debrid:** integração com **Real-Debrid**, **TorBox**, **AllDebrid** e **Premiumize** (opt-in via checkbox *Usar Debrid neste download*). Mensagens de erro claras em português e botão **Baixar sem Debrid** com 1 clique quando um provedor recusa o arquivo.
- **Armazenamento inteligente (SSD interno e externo USB):** cards ordenados automaticamente por espaço livre com destaque no maior disco, atalhos dinâmicos de pasta nas abas *Downloads*, *Debrid*, *Arquivos* e *Ajustes*, e aviso automático se o PS5 inverter `/mnt/usb0` e `/mnt/usb1` após reiniciar.
- **Interface responsiva estilo PS5 (100% ES5):** compatível com o navegador interno do PS5 e telas pequenas de celular, com toasts escuros, navegador de arquivos e logs ao vivo.
- **Notificações nativas no PS5:** alertas via `sceNotificationSend` ao iniciar, concluir, capturar link ou falhar um download (configuráveis em *Ajustes*).
- **100% offline na rede local:** interface, QR Code, ícone e certificados raiz embutidos no próprio `.elf`.

## Como funciona no USB/exFAT

Em sistemas **exFAT** (comuns em SSDs/HDs externos no PS5), saltar diretamente para offsets distantes em um arquivo vazio força o driver do kernel a preencher zeros fisicamente até aquela posição, travando o disco e o console.

O motor de janela deslizante sequencial do FlowDL resolve isso mantendo até 64 conexões paralelas em RAM (blocos de 2 MB, máximo de 128 MB) e descarregando cada bloco **rigorosamente em ordem** no arquivo `.flowpart` — alcançando alta velocidade constante mesmo em arquivos acima de 120 GB direto no SSD externo, sem travamentos e com apenas 1× o espaço em disco.

## Instalação no PS5

1. Instale pelo **Payload Manager NG** usando a fonte oficial:
   ```text
   https://raw.githubusercontent.com/PauloHenriqueJr/ps5-flowdl/main/payloads.json
   ```
   Ou baixe `FlowDL_v1.0.0.elf` (e `FlowDL_v1.0.0.elf.sha256`) na página de [Releases](https://github.com/PauloHenriqueJr/ps5-flowdl/releases/latest).
2. Execute o payload — uma notificação exibirá o endereço do painel:
   ```text
   http://<IP-do-PS5>:8135/
   ```
3. Abra pela aba **Mídia** (`FlowDL`) no PS5 ou escaneie o QR Code com o celular.

## Compilação

Requisitos:
- [`ps5-payload-sdk`](https://github.com/ps5-payload-dev/sdk)
- LLVM/Clang 18 (`brew install llvm@18` no macOS)
- Python 3 (gera `src/web_ui.h`, `src/icon_png.h` e `src/certs_pem.h`)

```bash
export PS5_PAYLOAD_SDK=/caminho/para/ps5-payload-sdk
export LLVM_CONFIG=/opt/homebrew/opt/llvm@18/bin/llvm-config
make clean all
```

Artefatos gerados: `FlowDL_v1.0.0.elf` e `FlowDL_v1.0.0.elf.sha256`.

## Estrutura do projeto

```text
src/
  common.h     # Estruturas, constantes e protótipos compartilhados
  main.c       # Inicialização, substituição segura de instância e sinais
  engine.c     # Motor libSceHttp/SSL com janela deslizante sequencial (1–64 conexões)
  catch.c      # Captura automática de links diretos a partir do navegador do PS5
  debrid.c     # Integração opt-in Real-Debrid, TorBox, AllDebrid e Premiumize
  server.c     # Servidor HTTP e API REST na porta 8135
  launcher.c   # Registro automático do atalho FLWD00001 na aba Mídia
  util.c       # Logs, JSON, statfs, IP local e notificações nativas
web/
  index.html   # Painel web responsivo 100% ES5 + QR Code offline
certs/
  mozilla-roots.pem
Makefile
```

## Segurança e privacidade

- Use o painel apenas em rede local confiável (não exige senha).
- As chaves de API de Debrid ficam salvas localmente em `/data/flowdl/debrid.json` e nunca são exibidas de volta na interface ou gravadas nos logs.

## Licença

Distribuído sob a licença **GPL-3.0**. Veja o arquivo [LICENSE](LICENSE) para mais detalhes.
