# Mother 3 Native

**MOTHER 3 rodando nativo no Windows, em português, inglês ou japonês e em widescreen de verdade.**

Não é emulador: o código do jogo foi convertido em um programa de PC. A imagem original de 240×160 continua igual, e o mundo, as batalhas e os menus foram estendidos até as bordas da sua tela.

![O jogo no Game Boy Advance e no Mother 3 Native, lado a lado](docs/media/comparacao.gif)

## Idiomas

O menu **Language** troca o jogo inteiro e o menu do port: textos, letreiros e telas de abertura. Os saves funcionam nos três idiomas.

![O jogo e o menu em português, inglês e japonês](docs/media/idiomas.gif)

## Zoom

O mesmo momento nos três níveis do menu. O jogo mostra mais cenário, sem esticar nada.

![Os três níveis de zoom: Original, Recomendado e Distante](docs/media/zoom.png)

## Cutscenes

Todas as cutscenes do jogo foram ajustadas manualmente para não quebrar em widescreen com o zoom Recomendado.

No original, os personagens param assim que saem da tela de 240×160. Com a imagem ampliada, eles ficariam parados à vista de todos, como o javali e o alce nesta cena do começo do capítulo 1. No port, eles correm até a borda.

![A mesma cena só com a tela ampliada e no Mother 3 Native](docs/media/cutscene.gif)

## Câmera

O analógico direito espia os arredores. Ao soltar, a câmera volta para o personagem.

![A câmera acompanhando o analógico direito](docs/media/camera.gif)

## Telas refeitas em widescreen

| Batalhas e magias | Diário de Batalhas |
|:---:|:---:|
| ![Batalha em widescreen](docs/media/batalha.gif) | ![Diário de Batalhas em widescreen](docs/media/diario.gif) |
| **Loja** | **Mapa rápido** |
| ![Loja em widescreen](docs/media/loja.png) | ![Mapa rápido sobre o jogo](docs/media/mapa.png) |

## Menu do port

| Melhorias | Depuração |
|:---:|:---:|
| ![Menu Melhorias](docs/media/melhorias.png) | ![Menu Depuração](docs/media/depuracao.png) |

O menu Depuração começa escondido. O código que o libera está em **Ajuda > Sobre**.

## Discord

O seu perfil mostra o capítulo, o lugar ou a batalha em que você está e há quanto tempo está jogando (Rich Presence). Dá para desligar em **Melhorias**.

![Como o jogo aparece no perfil do Discord, explorando e em batalha](docs/media/discord.png)

## O que muda em relação ao original

| | Game Boy Advance | Mother 3 Native |
|---|---|---|
| **Imagem** | 240×160 | 3:2, 16:9, 21:9, 32:9 ou ajustada à janela, com três níveis de zoom |
| **Idioma** | Um por cartucho | Português, inglês e japonês no menu, com os mesmos saves |
| **Abertura** | Resolução original | Telas em HD |
| **Saves** | 2 espaços | 99 espaços, um deles com salvamento automático |
| **Mapa** | Tela separada | Também aparece sobre o jogo ao segurar R |
| **Música** | Recomeça ao passar para a área vizinha | Continua do mesmo ponto, com volumes separados de música e efeitos |
| **Diário de Batalhas** | Só os lados do inimigo que você já viu | Opção de liberar frente e costas |
| **Desafios** | Modo difícil atrás de um nome secreto | Modo difícil e Jogatina nível 1 direto no menu |
| **Controles** | Fixos | Teclado e controle configuráveis |

## Instalar

1. Baixe o instalador em [Releases](../../releases).
2. Indique a **ROM japonesa** de MOTHER 3 e a **BIOS do GBA**.
3. Clique em **Instalar**. As traduções são aplicadas automaticamente e o jogo já vem nos três idiomas.

Para atualizar depois, use **Ajuda > Verificar atualizações** no menu do jogo. Os saves e as configurações continuam os mesmos.

A ROM e a BIOS **não estão incluídas** e não são fornecidas aqui: use cópias suas. O instalador confere as duas antes de começar.

| Arquivo | SHA-1 |
|---|---|
| ROM japonesa | `4f0f493e12c2a8c61b2d809af03f7abf87a85776` |
| BIOS do GBA | `300c20df6731a33952ded8c436f7f186d25d3492` |

Feito para Windows de 64 bits (testado no Windows 10).

## Compilar

O passo a passo está em [docs/COMPILAR.md](docs/COMPILAR.md).

## Créditos

Este projeto só existe por causa do trabalho destas pessoas. A lista completa está em [CREDITOS.md](CREDITOS.md).

- **MOTHER 3**: Shigesato Itoi, Nintendo, Brownie Brown e HAL Laboratory.
- **Tradução em português**: equipe [EarthBound Brasil](http://www.earthboundbrasil.com), com Alex Foffano e Jared Morgan.
- **Tradução em inglês**: [Tomato, JeffMan, Chewy e equipe](http://mother3.fobby.net), que também ajudaram a versão em português. A v1.3, usada aqui, é de lorenzoone.
- **gbarecomp e EmeraldRecomp**, a tecnologia que torna o port possível: [Matthew Stanley (mstan)](https://github.com/mstan) e colaboradores.
- **Mother3Recomp**, o projeto de onde este partiu: [agray0425](https://github.com/agray0425/Mother3Recomp).
- **Descompilação de MOTHER 3**: [Kurausukun](https://github.com/Kurausukun/mother3) e colaboradores.

## Licença e aviso legal

O código segue a [PolyForm Noncommercial 1.0.0](LICENSE): uso não comercial apenas. Componentes de terceiros mantêm as próprias licenças.

Projeto de fã, gratuito e sem vínculo com a Nintendo, a HAL Laboratory, a Brownie Brown ou Shigesato Itoi. MOTHER 3 e suas imagens pertencem aos respectivos donos. Este repositório não contém ROM nem BIOS.
