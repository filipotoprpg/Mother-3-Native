# Compilar o Mother 3 Native

Só é necessário para quem quer mexer no código. Para jogar, use o instalador.

## 1. Ferramentas

Instale o [Git](https://git-scm.com) e o [MSYS2](https://www.msys2.org) na pasta padrão (`C:\msys64`). No terminal do MSYS2:

```
pacman -S mingw-w64-x86_64-gcc mingw-w64-x86_64-cmake mingw-w64-x86_64-ninja mingw-w64-x86_64-SDL2
```

## 2. Código

No PowerShell:

```powershell
git clone https://github.com/filipotoprpg/Mother-3-Native.git
cd Mother-3-Native
git submodule update --init recomp-ui gbarecomp/external/arm-recomp-core
```

Os submódulos em `third_party` são apenas referência e não entram na compilação.

## 3. Seus arquivos

| Arquivo | Onde colocar | SHA-1 |
|---|---|---|
| ROM japonesa com o patch em português já aplicado | `variants\mother3ptbr\roms\mother3_ptbr.gba` | `330c62deaf9d285ce316e13a65feb784cec9030f` |
| BIOS do GBA | `gbarecomp\bios\gba_bios.bin` | `300c20df6731a33952ded8c436f7f186d25d3492` |

O Git ignora os dois.

## 4. Compilar

```powershell
.\tools\build.ps1 -Target Mother3RecompPTBR -Regen
```

`-Regen` converte o código da ROM e da BIOS em C++. Use-o na primeira vez e sempre que alterar um `game.toml`. Nas demais, basta:

```powershell
.\tools\build.ps1 -Target Mother3RecompPTBR
```

O jogo fica em `build\Mother3RecompPTBR.exe`.

## Onde está cada coisa

| Pasta | Conteúdo |
|---|---|
| `src` | O port: widescreen, telas, melhorias e menus |
| `gbarecomp` | O recompilador e o motor que executa o jogo |
| `variants` | Configuração de cada versão do jogo |
| `tools/installer` | O instalador |
| `docs` | Notas técnicas, em inglês |
