# OpenFG

[English](README.md) | Português (Brasil) | [简体中文](README.zh-CN.md)

> **Este projeto acabou.** A última versão é a 0.1.5, lançada em dezembro de 2026. Ela continua funcionando e pode ser baixada,
> mas ninguém a mantém: não haverá correções nem suporte a drivers ou jogos novos, e issues e pull requests podem ficar
> sem resposta.
>
> O código é software livre sob a GPL-3.0-or-later. Forks são bem-vindos: mantenha a licença e os créditos, e use um nome
> seu. Comece pelo [BUILDING.md](BUILDING.md). Veja também os [problemas conhecidos](https://github.com/MatheusFerreiraS/OpenNR-OptiScaler/blob/dlss-neural-rendering/KNOWN-ISSUES.md)
> e os [drivers futuros](https://github.com/MatheusFerreiraS/OpenNR-OptiScaler/blob/dlss-neural-rendering/FUTURE-DRIVERS.md) (em inglês).

O OpenFG roda o DLSS Frame Generation (DLSS-G) da NVIDIA em placas AMD Radeon RX 9000 (RDNA4), com kernels escritos do
zero. É o runtime de geração de quadros do projeto OpenNR: quando um jogo liga o DLSS Frame Generation, o OptiScaler
entrega os quadros ao OpenFG. Placas RX 7000 e gráficos integrados RDNA3 / RDNA 3.5 são experimentais.

**Estado:** 0.1.5, a última versão, dezembro de 2026. O Linux pelo Proton é experimental.

Copyright (c) 2026 OpenNR. Licença: GPL-3.0-or-later (veja [Licença](#licença)).

Discord: <https://discord.gg/2Tvt9KNWTt> · Ko-fi: <https://ko-fi.com/T6T213OVFE>

## Requisitos

- **Placa**: uma RX 9000 (RDNA4). Placas RX 7000 e gráficos RDNA3 / RDNA 3.5 são experimentais, com um conjunto de
  kernels próprio (`openfg\net-gfx11\`); deram quadros corretos em quatro máquinas (duas RX 7900 XTX, uma RX 7800 XT e
  uma Radeon 8060S). RX 6000 e placas mais antigas não são suportadas.
- **Driver**: um driver AMD Adrenalin atual (feito e testado com o 26.11.2 e o 26.12.1). Para drivers mais
  novos que esta versão, veja o [FUTURE-DRIVERS.md](https://github.com/MatheusFerreiraS/OpenNR-OptiScaler/blob/dlss-neural-rendering/FUTURE-DRIVERS.md) (em inglês). No Linux, o RADV do Mesa: veja
  [OpenNR no Linux](https://github.com/MatheusFerreiraS/OpenNR-OptiScaler/blob/dlss-neural-rendering/docs/LINUX.pt-BR.md).
- **Jogo**: um jogo com DLSS Frame Generation (Streamline). D3D12; no OptiScaler OpenNR também D3D11 (pela ponte D3D12
  dele) e Vulkan (experimental).
- **Arquivo da NVIDIA**: o `nvngx_dlssg.dll` do próprio jogo. O OpenFG lê os pesos da rede dele, no PC do jogador. Os
  arquivos 310.x conferidos até agora (310.1.0, 310.6.0, 310.7.128, 310.9.1, 310.9.16) têm os mesmos pesos; o 3.5.0 tem
  outra rede e não é suportado. Este projeto não distribui nenhum arquivo da NVIDIA.

## Instalação e uso

### No OptiScaler OpenNR

O OpenFG vem embutido no [fork OpenNR do OptiScaler](https://github.com/MatheusFerreiraS/OpenNR-OptiScaler). Coloque o
`OpenFgRuntime.dll` e a pasta `openfg\` ao lado do OptiScaler e, no `OptiScaler.ini`:

```
[FrameGen]
FGInput=dlssg
FGOutput=openfg
```

Assim o OpenFG responde pelo DLSS Frame Generation do jogo: a opção de geração de quadros e o multiplicador do próprio jogo o ligam, e o
Streamline do jogo dá o ritmo do 2X e do 3X. As opções ficam no menu do Insert e em `[FrameGen]`:

| Opção | Padrão | O que faz |
|---|---|---|
| `OpenFGPreset` | `C` | `C` = FG Lite (a rede mais leve); `A` = FG Lite mais uma segunda rede, cerca de 4 vezes o custo por quadro gerado |
| `OpenFGMaxGenerated` | `2` (3X) | quadros gerados por quadro real oferecidos ao jogo, de 1 a 5. De 3 a 5 (4X a 6X) é para teste: o próprio OptiScaler apresenta e dá o ritmo |
| `OpenFGPacerWithReShade` | `true` | com o ReShade carregado pelo OptiScaler, o OptiScaler apresenta e dá o ritmo também no 2X e no 3X, para os quadros gerados chegarem à tela |
| `OpenFGEvenSpacing` | `true` | 4X ou mais: quadros gerados e o real com o mesmo espaçamento (gráfico de frame time mais suave; o quadro real aparece alguns ms depois) |
| `OpenFGEarlyStart` | `true` | 4X ou mais: cada quadro gerado é marcado como pronto sozinho e o primeiro é apresentado assim que fica pronto. Fora de jogo (teste de ritmo numa RX 9070 XT), o quadro real foi apresentado 0,6 a 1,2 ms antes com o preset C em 4X e 6X e 5,3 ms antes com o preset A em 6X, com o mesmo ritmo |
| `OpenFGUiRecompose` | ligado quando o jogo dá a imagem sem HUD e a textura de UI | os quadros gerados saem da imagem sem HUD, com a UI do quadro real mais próximo por cima, e o HUD não anda com a câmera |
| `OpenFGSharpWarp` | `false` | experimental: quadros gerados mais nítidos com fps base alto; pode deixar rastro em movimento rápido com 30-40 fps reais |
| `OpenFGReflectionGuard` | `true` | só com `OpenFGSharpWarp`: reflexos que os vetores de movimento do jogo não movem aparecem uma vez em vez de duas |
| `OpenFGVulkan` | `false` | experimental: OpenFG em jogos Vulkan, na swapchain do FSR FG |
| `OpenFGFinalImage` | `false` | experimental: OpenFG em jogos sem upscaler, usando o movimento do NR de imagem final |

### Como plugin do OptiScaler oficial

São dois plugins. O `openfg-amd.asi`, escrito pelo TheAutomatic, é para o OptiScaler 0.10 (as versões nightly com a API de
plugins): copie `OptiScaler\plugins\openfg-amd.asi` e a pasta `openfg-amd\` para o lado do OptiScaler e use `[Plugins]
LoadAsiPlugins=true`. O `OpenFG.asi`, o plugin das versões passadas, é para o OptiScaler 0.9.5 e anteriores; o resto desta
seção é sobre ele.

O `OpenFG.asi` funciona com o OptiScaler oficial (testado com o 0.9.5), até 3X. No nosso fork o plugin se desliga
sozinho, porque o OpenFG já vem embutido.

1. Ao lado do OptiScaler: a pasta `openfg\` e o `OpenFG.ini` (opcional; o plugin escreve um com os padrões).
2. Na pasta `plugins\` do OptiScaler: `OpenFG.asi`.
3. No `OptiScaler.ini`: `[Plugins] LoadAsiPlugins=true` e `[FrameGen] FGInput=nukems`, `FGOutput=nukems` (siga o guia
   do OptiScaler para esse modo). Se o OpenFG não puder rodar, a geração de quadros do próprio OptiScaler assume.
4. Ligue o DLSS Frame Generation no jogo.

No jogo, a barra lateral do OpenFG abre e fecha com a tecla do menu do OptiScaler (**Insert**), ao lado do menu dele, ou
sozinha com **Ctrl+F10**; **Esc** fecha. Ela tem liga / desliga, preset, até 2X ou 3X, sharp warp, proteção de reflexos e
uma tabela de estado, em inglês, português ou chinês. As teclas podem ser trocadas no `OpenFG.ini` (`[Overlay] MenuKey`,
`[Overlay] PanelKey`).

## Desempenho e qualidade

Tempo de GPU em 1080p, preset C, fora de jogo (quadro real / cada quadro gerado):

| Placa | Quadro real | Quadro gerado |
|---|---|---|
| RX 9070 XT | 0,77 ms | 0,18 ms |
| RX 7900 XTX (duas máquinas) | 0,69 ms | 0,16 ms |
| RX 7800 XT | 1,15 ms | 0,27 ms |
| Radeon 8060S | 2,30 ms | 0,58 ms |

Para comparar, o DLSS-G da NVIDIA numa RTX 5060 Ti levou 0,23 ms por quadro gerado no preset C e 0,94 ms no preset A.

A tabela é da 0.1.0. A 0.1.2 é mais rápida, com a mesma imagem byte a byte. Na RX 9070 XT, medido com o cronômetro por
passe ligado (ele soma cerca de 5%), o quadro real do preset C foi de 0,81 para 0,68 ms em 1080p, de 1,31 para 1,20 ms
em 1440p e de 1,95 para 1,84 ms em 4K, e cada quadro gerado de 0,18 para 0,17, de 0,32 para 0,30 e de 0,78 para
0,70 ms. O quadro real do preset A foi de 1,13 para 0,64 ms em 1080p e de 1,86 para 1,09 ms em 1440p. As outras placas
não foram medidas de novo.

Qualidade contra os quadros gerados pela própria NVIDIA (RTX 5060 Ti, mesmas entradas), PSNR de cada quadro gerado no
quadro 10 de uma sequência, fora de jogo:

| Caso | Quadros gerados |
|---|---|
| 1080p, 4X, preset C | 64,87 / 64,76 / 65,05 dB |
| 1440p, 4X, preset C | 66,87 / 66,78 / 66,72 dB |
| 1080p, 4X, preset A | 64,02 / 63,25 / 64,40 dB |
| 1080p, 6X, preset C | de 64,49 a 65,12 dB |

Jogado no Cyberpunk 2077 (no nosso fork e no plugin) e no Neverness to Everness (1440p, 3X, preset C, com o OpenRR).

## Como funciona

- O preset C roda a rede pequena de geração de quadros da NVIDIA (DL1Net); o preset A acrescenta a segunda (DL2Net). Em
  volta delas, uns 25 kernels escritos à mão fazem os vetores de movimento, os passes push-pull e a
  mistura, como o runtime da NVIDIA faz.
- O runtime lê os pesos do `nvngx_dlssg.dll` do jogador achando o código que os carrega, não por posições fixas.
- Os kernels são shaders de computação GLSL nossos, compilados para SPIR-V. Rodam no próprio dispositivo do jogo e são
  gravados na command list do jogo.

### Sala limpa

- Os kernels, o carregador de pesos e o runtime são trabalho nosso. Nenhum port GPL nem mod de geração de quadros de
  terceiros foi aberto ou usado, e nenhum código do OptiScaler foi copiado para cá.
- O que as redes e os kernels fazem foi descoberto a partir da DLL da NVIDIA, dos cabeçalhos públicos do SDK e da saída
  real de uma placa RTX, e a saída é conferida contra isso.
- Nenhum binário, peso ou kernel extraído da NVIDIA está neste repositório ou nos pacotes dele.

## Como compilar

O [BUILDING.md](BUILDING.md) tem todas as opções, os outros conjuntos de kernels e os testes. O [DEVELOPMENT.md](DEVELOPMENT.md) explica o
código, para quem quiser continuar o projeto. Os dois estão em inglês.

Precisa do Visual Studio 2026 (MSVC), CMake 3.24 ou mais novo, o Vulkan SDK (pelo `glslangValidator` e pelo `dxc`) e Python 3 com
NumPy.

```
cmake -S runtime -B runtime/build -G "Visual Studio 18 2026" -A x64
cmake --build runtime/build --config Release
python tools/fg_rt.py init --dll <caminho do nvngx_dlssg.dll>
python tools/fg_rt.py stage <pasta do pacote>
```

`runtime\build\stage\` tem o `OpenFgRuntime.dll`, os kernels em `openfg\` e o `asi\OpenFG.asi`. O `fg_rt.py init`
compila os kernels da rede para as resoluções de saída comuns (roda numa placa suportada), e o `stage` grava a pasta
`openfg\` de um pacote com os dois conjuntos de kernels. A interface C está em `runtime\include\openfg_api.h`.

## Limites conhecidos

- O HUD é o maior problema que resta em alguns jogos, principalmente quando o jogo não dá a imagem sem HUD.
- 4X a 6X têm o ritmo dado pelo OptiScaler e são para teste. O espaçamento uniforme aumenta a latência (num teste no
  Cyberpunk 2077, de 41,6 ms para 50,4 ms).
- O preset A custa cerca de 4 vezes mais por quadro gerado, funciona até 1440p e não aceita swapchain FP16
  (scRGB).
- O plugin: só D3D12, até 3X, o Streamline do jogo dá o ritmo dos quadros.
- Linux: só a RX 9070 XT foi testada, e o ritmo dos quadros é menos uniforme que no Windows.
- Não testado: Vulkan e D3D11 em mais jogos, HDR10 com o plugin, o plugin na RX 7000, o OptiScaler 10 dentro de um
  jogo.

## Projetos relacionados

- [OpenRR](https://github.com/OpenNeuralRendering/OpenRR): DLSS Ray Reconstruction em AMD.
- [OpenSR](https://github.com/OpenNeuralRendering/OpenSR): DLSS Super Resolution em AMD.
- [Fork OpenNR do OptiScaler](https://github.com/MatheusFerreiraS/OpenNR-OptiScaler) e o
  [OpenNR Installer](https://github.com/zmodelerlover/OpenNR-Installer/releases).

## Créditos

- TheAutomatic: a barra lateral do plugin é adaptada do menu dele, e trabalho no runtime (achar a GPU verdadeira,
  checagens de segurança ao carregar, R9G9B9E5).
- Os jogadores que testaram o OpenFG nos seus jogos e rodaram os kits de teste da RX 7000.

## Licença

Copyright (c) 2026 OpenNR.

O OpenFG é software livre sob a GNU General Public License, versão 3 ou (a seu critério) qualquer versão posterior
(GPL-3.0-or-later). O texto completo está em [`LICENSE`](LICENSE). As partes de terceiros seguem as próprias licenças,
listadas em [`THIRD_PARTY.md`](THIRD_PARTY.md).

mochizuki0323, TheAutomatic e PotterSkxawng também podem usar este código sob a licença MIT: veja [`MIT-PERMISSION.md`](MIT-PERMISSION.md).

Os builds de teste distribuídos antes desta mudança saíram sob a licença MIT e continuam sob ela.

NVIDIA, DLSS e os modelos do DLSS são da NVIDIA. Este projeto não tem ligação com a NVIDIA nem com a AMD.
