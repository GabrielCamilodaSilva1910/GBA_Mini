# GBA mini

Um emulador de Game Boy Advance (GBA) desenvolvido em C++17 com foco em ser o mais leve, minimalista e direto possível.

## Objetivo

O objetivo deste projeto é implementar um emulador de Game Boy Advance em C++ mantendo o consumo de recursos e a complexidade de código no mínimo possível, priorizando desempenho e simplicidade na arquitetura.

## Tecnologias Utilizadas

* **Linguagem:** C++17
* **Gráficos e Janela:** SDL2 (linkado estaticamente, já embutido no executável)
* **Plataforma:** Windows 64 bits (compilado com MinGW/MSYS2 `g++`)

## Como Executar

1. Baixe o `gba_mini.exe` na aba [Releases](../../releases) deste repositório (ou compile o projeto, veja a seção abaixo).
2. Execute o programa. Ele é um **arquivo único**: não precisa de nenhuma DLL nem de instalação.
3. Clique em **"ESCOLHA SUA ROM"** (ou selecione o arquivo `.gba`) para iniciar.

> Este projeto não inclui jogos. Use apenas ROMs que você tenha direito de usar.

> Como o executável não é assinado digitalmente, o Windows SmartScreen pode mostrar o aviso "O Windows protegeu seu PC". Clique em **Mais informações → Executar assim mesmo**.

<p align="center">
  <img width="720" height="480" alt="image" src="https://github.com/user-attachments/assets/c6e9a2b3-ed92-4911-8546-6acd9972e308" />
</p>

## Como Compilar (Windows / MSYS2 UCRT64)

### Requisitos

1. **MSYS2** com o compilador instalado. No terminal **MSYS2 UCRT64**:

   ```bash
   pacman -S mingw-w64-ucrt-x86_64-gcc
   ```

2. **Pacote de desenvolvimento do SDL2 para MinGW** (`SDL2-devel-2.x.x-mingw.tar.gz`), disponível na [página de releases do SDL](https://github.com/libsdl-org/SDL/releases). Descompacte o pacote e renomeie a pasta `SDL2-2.x.x` para `SDL2`, na raiz do projeto, de modo que existam:

   * `SDL2/x86_64-w64-mingw32/include`
   * `SDL2/x86_64-w64-mingw32/lib` (com o arquivo `libSDL2.a`)

### Compilação

No terminal **MSYS2 UCRT64**, dentro da pasta do projeto:

```bash
g++ -O2 -std=c++17 src/gba_mini.cpp -o gba_mini.exe -I./SDL2/x86_64-w64-mingw32/include -L./SDL2/x86_64-w64-mingw32/lib -static -s -lmingw32 -lSDL2main -lSDL2 -mwindows -lcomdlg32 -Wl,--dynamicbase -Wl,--nxcompat -Wl,--high-entropy-va -lm -ldinput8 -ldxguid -ldxerr8 -luser32 -lgdi32 -lwinmm -limm32 -lole32 -loleaut32 -lshell32 -lsetupapi -lversion -luuid
```

O que cada parte faz:

* `-static`: embute o SDL2 e o runtime do compilador dentro do `.exe`. É por isso que o programa **não precisa de `SDL2.dll` nem de `libwinpthread-1.dll`**.
* `-s`: remove os símbolos de depuração e deixa o executável bem menor.
* `-ldinput8 ... -luuid`: bibliotecas do próprio Windows que o SDL2 usa quando é linkado estaticamente.

> Use o terminal **MSYS2 UCRT64**. No PowerShell, os argumentos `-Wl,...` precisam ficar entre aspas, senão o comando falha.

Para conferir que o executável não depende das DLLs:

```bash
objdump -p gba_mini.exe | grep "DLL Name"
```

A lista só deve ter DLLs do Windows. `SDL2.dll` e `libwinpthread-1.dll` **não** podem aparecer.

## Estrutura do Projeto

```text
├── src/
│   └── gba_mini.cpp   # Código-fonte em C++ (CPU, memória, PPU, janela SDL2), em arquivo único
├── SDL2/              # (não versionada) pacote de desenvolvimento do SDL2, só para compilar
├── .gitignore
├── LICENSE
└── README.md          # Documentação do projeto
```

## Controles Padrões

| Tecla | Botão GBA |
| :--- | :--- |
| **Setas direcionais** | D-Pad |
| **Z** | A |
| **X** | B |
| **A** | L |
| **S** | R |
| **Enter** | Start |
| **Backspace** | Select |

## Avisos
* Este projeto não é afiliado, associado nem endossado pela Nintendo. "Game Boy Advance" e "Nintendo" são marcas registradas de seus respectivos donos.

* Este projeto não inclui jogos (ROMs) nem BIOS. Use apenas ROMs que você tenha direito de usar.

* Parte do código deste projeto foi escrita com auxílio de inteligência artificial.

## Licença

Este projeto é distribuído sob a licença MIT.

Este projeto utiliza o **SDL2** (*Simple DirectMedia Layer*), que é distribuído sob a **zlib License**. O executável publicado inclui o SDL2 linkado estaticamente. Consulte a licença oficial no [repositório do projeto](https://github.com/libsdl-org/SDL) para os termos completos.
