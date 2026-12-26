# Compilar o Mother 3 Native

Só é necessário para quem quer mexer no código. Para jogar, use o instalador.

## 1. Ferramentas

Instale o [Git](https://git-scm.com) e o [MSYS2](https://www.msys2.org) na pasta padrão (`C:\msys64`). No terminal do MSYS2:

```
pacman -S mingw-w64-x86_64-gcc mingw-w64-x86_64-cmake mingw-w64-x86_64-ninja mingw-w64-x86_64-SDL2 mingw-w64-x86_64-python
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
| ROM japonesa com o patch em inglês v1.3 já aplicado | `variants\mother3en\roms\mother3_en.gba` | `306fb8874533b0fd0796208faa8bed2db4ae77fb` |
| ROM japonesa | `variants\mother3\roms\mother3_jpn.gba` | `4f0f493e12c2a8c61b2d809af03f7abf87a85776` |
| BIOS do GBA | `gbarecomp\bios\gba_bios.bin` | `300c20df6731a33952ded8c436f7f186d25d3492` |

O Git ignora todos eles.

## 4. Compilar

```powershell
.\tools\build.ps1 -Target Mother3RecompPTBR -Regen
```

`-Regen` converte o código das ROMs e da BIOS em C++. As três versões ficam no mesmo programa. Use-o na primeira vez e sempre que alterar um `game.toml`. Nas demais, basta:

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
