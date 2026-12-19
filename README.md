<div align="center">

# FlowDL

Gerenciador de downloads direto e painel web nativo para consoles PlayStation 5 desbloqueados.

**[Baixar última versão (Releases)](https://github.com/PauloHenriqueJr/ps5-flowdl/releases/latest)** • **[Compilação](#compilação)** • **[Como funciona](#por-que-o-flowdl-não-trava-no-usb)**

</div>

## Principais recursos

- **Atalho nativo na aba Mídia do PS5 (`FLWD00001`):** ao iniciar, o FlowDL registra automaticamente um atalho na aba **Mídia** do console com ícone próprio, abrindo o painel em `http://127.0.0.1:8135/`.
- **QR Code offline para celular:** gera automaticamente o QR Code do endereço `http://<IP-do-PS5>:8135/` direto no painel (sem depender de CDN externa), além do botão **Copiar link** para enviar downloads pelo celular.
- **Multi-conexão de até 64 conexões simultâneas:** escolha `Auto`, `1`, `4`, `8`, `16`, `32` ou **`64` conexões** diretamente no painel, funcionando tanto no **SSD interno (`/data`)** quanto no **SSD/HD externo USB (`/mnt/usb0`, `/mnt/usb1`, `/mnt/ext0`)**.
- **Escrita serializada em blocos de 1 MB (anti-travamento USB/exFAT):** cada worker preenche seu próprio buffer de 1 MB em RAM e descarrega sob mutex único via `pwrite()`, evitando o travamento de escrita aleatória pequena no USB.
- **Pausa e cancelamento instantâneos:** aborta **todas** as requisições ativas simultaneamente via `sceHttpAbortRequestForce`.
- **Retomada real (Resume):** persiste a fila em `/data/flowdl/queue.json` e o progresso exato de cada segmento em `/data/flowdl/seg_<id>.bin`.
- **Proteção contra links de página web:** detecta respostas `text/html` e exibe um erro claro em português em vez de baixar lixo ou travar a fila.
- **Verificação de espaço livre em tempo real:** exibe uso e espaço disponível de `/data`, `/mnt/usb0` e `/mnt/usb1` e bloqueia downloads que não cabem no destino.
- **Navegador de arquivos e logs ao vivo:** navegue pelas pastas do console e acompanhe `/data/flowdl/flowdl.log` diretamente pelo painel.
- **Notificações nativas no PS5:** alertas via `sceNotificationSend` ao iniciar, concluir ou falhar um download (podem ser desativadas em Ajustes).
- **100% offline na rede local:** a interface web é embutida no próprio `.elf`, sem depender de CDNs externas.

## Por que o FlowDL não trava no USB?

Em testes reais no PS5 (firmware 13.60), downloads com 32–64 conexões simultâneas funcionam bem no SSD interno (`/data`), mas travam ao fazer escrita aleatória em pendrives/HDs externos USB/exFAT (`/mnt/usb1`), chegando a ficar minutos sem avançar e ignorando pedidos de pausa/cancelamento.

O FlowDL resolve isso usando:
1. Gravação **sequencial** com buffer de **2 MB em RAM** antes de descarregar em disco.
2. Timeouts explícitos de resolução, conexão, envio e recebimento.
3. Abort imediato do request HTTP ativo ao pausar ou cancelar.

## Instalação no PS5

1. Baixe `FlowDL_v1.1.0.elf` (e opcionalmente `FlowDL_v1.1.0.elf.sha256`) na página de [Releases](https://github.com/PauloHenriqueJr/ps5-flowdl/releases/latest).
2. Envie o arquivo pelo seu payload loader preferido (ou gerencie pelo Payload Manager).
3. Ao iniciar, o console exibirá uma notificação com o endereço do painel:
   ```
   http://<IP-do-PS5>:8135/
   ```

## Compilação

Requisitos:
- [`ps5-payload-sdk`](https://github.com/ps5-payload-dev/sdk)
- LLVM/Clang 18 (`brew install llvm@18` no macOS)
- Python 3 (apenas para gerar `src/web_ui.h` a partir de `web/index.html`)

```bash
export PS5_PAYLOAD_SDK=/caminho/para/ps5-payload-sdk
export LLVM_CONFIG=/opt/homebrew/opt/llvm@18/bin/llvm-config
make
```

Os artefatos gerados serão `FlowDL_v1.0.0.elf` e `FlowDL_v1.0.0.elf.sha256`.

## Estrutura do projeto

```text
src/
  common.h    # Tipos, constantes e interfaces compartilhadas
  main.c      # Inicialização, sinais e encerramento limpo
  engine.c    # Motor de download HTTP/HTTPS (libSceHttp/libSceSsl)
  server.c    # Servidor HTTP/API embutido na porta 8135
  util.c      # Logs, JSON, statvfs, URL decode e toast do PS5
web/
  index.html  # Interface web (embutida no ELF na compilação)
tools_gen_ui.py
Makefile
```

## Licença

Distribuído sob a licença **GPL-3.0**. Veja o arquivo [LICENSE](LICENSE) para mais detalhes.
