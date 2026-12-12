<p align="center">
  <picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/header/graph.svg?title=tucaVR&subtitle=Player+de+v%C3%ADdeo+2D%2F3D+imersivo+para+Meta+Quest+3&align=left&logo=https%3A%2F%2Fraw.githubusercontent.com%2FBGLuis%2FtucaVR%2Fmain%2Fdesign%2Flogo%2Fsimbolo.svg&mode=dark" /><img alt="tucaVR" src="https://shieldcn.dev/header/graph.svg?title=tucaVR&subtitle=Player+de+v%C3%ADdeo+2D%2F3D+imersivo+para+Meta+Quest+3&align=left&logo=https%3A%2F%2Fraw.githubusercontent.com%2FBGLuis%2FtucaVR%2Fmain%2Fdesign%2Flogo%2Fsimbolo.svg&mode=light" /></picture>
</p>

<p align="center"><a href="README.md">English</a> · <b>Português (BR)</b></p>

<p align="center">
  <picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/github/stars/BGLuis/tucaVR.svg?variant=secondary&size=sm&mode=dark" /><img alt="GitHub Stars" src="https://shieldcn.dev/github/stars/BGLuis/tucaVR.svg?variant=secondary&size=sm&mode=light" /></picture>
  <picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/github/forks/BGLuis/tucaVR.svg?variant=secondary&size=sm&mode=dark" /><img alt="GitHub Forks" src="https://shieldcn.dev/github/forks/BGLuis/tucaVR.svg?variant=secondary&size=sm&mode=light" /></picture>
  <picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/github/watchers/BGLuis/tucaVR.svg?variant=secondary&size=sm&mode=dark" /><img alt="Watchers" src="https://shieldcn.dev/github/watchers/BGLuis/tucaVR.svg?variant=secondary&size=sm&mode=light" /></picture>
  <picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/github/contributors/BGLuis/tucaVR.svg?theme=emerald&size=sm&mode=dark" /><img alt="Contributors" src="https://shieldcn.dev/github/contributors/BGLuis/tucaVR.svg?theme=emerald&size=sm&mode=light" /></picture>
  <picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/github/license/BGLuis/tucaVR.svg?variant=ghost&size=sm&mode=dark" /><img alt="License" src="https://shieldcn.dev/github/license/BGLuis/tucaVR.svg?variant=ghost&size=sm&mode=light" /></picture>
</p>

<p align="center">
  <img alt="Kotlin" src="https://shieldcn.dev/badge/Kotlin-2.4.21-7F52FF.svg?logo=kotlin&variant=branded&size=sm" />
  <img alt="Rust" src="https://shieldcn.dev/badge/Rust-stable-000000.svg?logo=rust&variant=branded&size=sm" />
  <img alt="C++" src="https://shieldcn.dev/badge/C%2B%2B-20-00599C.svg?logo=cplusplus&variant=branded&size=sm" />
  <img alt="Vulkan" src="https://shieldcn.dev/badge/Vulkan-padr%C3%A3o-AC162C.svg?logo=vulkan&variant=branded&size=sm" />
  <img alt="OpenXR" src="https://shieldcn.dev/badge/OpenXR-1.1.65-000000.svg?logo=khronosgroup&variant=branded&size=sm" />
  <img alt="Android" src="https://shieldcn.dev/badge/Android-SDK%2037-3DDC84.svg?logo=android&variant=branded&size=sm" />
</p>

> Esta é uma tradução do [README.md](README.md). A versão em inglês é a canônica; em caso de divergência, ela prevalece.

# 📖 Sobre

O **tucaVR** (de _Tamarutaca_, abreviado para _tuca_) é um player de mídia imersivo open source para **Meta Quest 3 / Quest 3s**. Ele roda como uma aplicação **100% VR** — uma `NativeActivity` com `com.oculus.vr.mode = vr_only`, sem nenhuma UI 2D clássica do Android — então o navegador de arquivos, as telas de rede, o navegador web e os controles de reprodução são todos renderizados como painéis interativos flutuando no espaço 3D.

O projeto é construído em três linguagens, cada uma fazendo o que faz de melhor (veja [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md) para os detalhes completos do pipeline):

```mermaid
graph LR
    K["<b>Kotlin</b><br/>shell do app, painéis de UI,<br/>credenciais, histórico, i18n"]
    C["<b>C++</b><br/>sessão OpenXR, loop de render<br/>Vulkan/GLES, input dos controles"]
    R["<b>Rust</b><br/>demux, decode por HW, áudio,<br/>protocolos de rede"]

    K -- "JNI" --> C
    C -- "C ABI" --> R
```

- **Kotlin** (`app/`) — shell Android e UI: `View`s puras do Android dentro de `android.app.Presentation`s sobre `VirtualDisplay`s nos painéis principais (incluindo a intro animada de marca em Lottie a 60 fps), e Jetpack Compose + Android System WebView no painel do navegador web embutido. Também cuida do armazenamento criptografado de credenciais, histórico/playlists/downloads/favoritos com Room e localização.
- **C++** (`native/`, C++20) — sessão OpenXR, swapchains e o loop de renderização. Vulkan é o backend padrão (independente do OVRFW), com o caminho OpenGL ES mantido como fallback congelado construído sobre o `SampleXrFramework` (OVRFW) da Meta. Os frames decodificados chegam como `AHardwareBuffer` e são ligados em zero-copy como texturas externas ou camadas diretas OpenXR.
- **Rust** (`rust/`) — cross-compilado para `aarch64-linux-android`. Demuxing com `ffmpeg-next`, decodificação por hardware via `ndk::MediaCodec` com fallback adaptativo, saída de áudio pelo Oboe e todos os clientes de protocolo de rede escritos em Rust puro (sem libs nativas de TLS/SSH, mantendo o cross-compile simples).

O Kotlin nunca chama o Rust diretamente: ele fala com o C++ por JNI, e o C++ é o único consumidor da API `extern "C"` da crate `bridge`.

### O que ele reproduz

| Área             | Suporte                                                                                                                                                                |
| ---------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| **Vídeo**        | H.264, H.265/HEVC e AV1 com decode por hardware (`MediaCodec`), fallback adaptativo de decoder e amostragem pela área visível (`crop rect`); containers via FFmpeg     |
| **3D / VR**      | 17 modos de tela: 2D plano, Side-by-Side e Over/Under (half e full), 360° e 180° mono/estéreo, Cubemap (3×2 e 6×1), EAC (3×2) e Fisheye 190° — com detecção automática |
| **Fotos**        | Fotos planas, 360° e 3D estereoscópicas apresentadas via camadas diretas OpenXR com orientação EXIF e detecção XMP GPano                                               |
| **Áudio**        | Saída via Oboe com sincronia A/V, áudio espacial (fixo no mundo ou na tela), seleção de faixa e controle de velocidade                                                 |
| **Legendas**     | Legendas embutidas e externas (ASS/SSA/SRT/VTT) com detecção automática de charset (`chardetng`)                                                                       |
| **Streaming**    | URLs diretas HTTP(S), HLS (inclusive segmentos criptografados em AES-128) e DASH                                                                                       |
| **Renderização** | Vulkan por padrão (camadas diretas OpenXR para vídeo e fotos, LUT / color grading, HDR, upscaling, foveated rendering, chroma key e passthrough); fallback em GLES     |

### De onde ele reproduz

| Protocolo           | Observações                                                                  |
| ------------------- | ---------------------------------------------------------------------------- |
| **SMB / CIFS**      | Cliente SMB2/3 em Rust puro, com reconexão automática para Wi-Fi instável    |
| **NFS**             | Navegar e reproduzir a partir de exports NFS                                 |
| **FTP**             | Cliente bloqueante em Rust puro                                              |
| **SFTP**            | Sobre SSH via `russh` — sem dependência de `libssh2`/OpenSSL                 |
| **WebDAV**          | Sobre HTTP(S) com parsing XML PROPFIND (RFC 4918)                            |
| **DLNA / UPnP**     | Device description + browsing DIDL-Lite                                      |
| **HTTP / HTTPS**    | URLs diretas, com `rustls` para TLS                                          |
| **Descoberta**      | Descoberta automática de servidores na rede local via mDNS / DNS-SD          |
| **Arquivos locais** | Navegação no armazenamento do dispositivo, com thumbnails e prévias de pasta |

As leituras remotas passam por um leitor com prefetch e chunking, que dispara _range requests_ concorrentes sobre uma mesma sessão — assim, dar seek num share do NAS não trava o loop de renderização.

### Qualidade de vida

- **Navegador web VR embutido** (Jetpack Compose + Android System WebView) em painel flutuante próprio, com detecção de mídia na página e controles de reprodução, **Abrir no Player** com ranking automático de qualidade, **Abrir no Meta Browser** (para WebXR imersivo completo e Widevine L1), favoritos, buscador configurável e teclado nativo do Quest isolado.
- **Conforto VR e ambientes**: hand tracking, seleção de mão dominante, modo deitado (_bed mode_), ambientes 3D selecionáveis e customizados, passthrough com suporte a chroma key / packed-alpha e ajuste de distância/FOV/brilho da tela.
- **Biblioteca e confiabilidade**: histórico de reprodução com "continuar assistindo" e prompt de retomada, playlists, downloads em segundo plano, thumbnails para arquivos locais e de rede, armazenamento criptografado de credenciais (`EncryptedSharedPreferences`), servidores salvos, ordenação/filtros, monitoramento térmico e UI localizada em inglês, português-BR e espanhol (veja [`docs/i18n.md`](docs/i18n.md) para diretrizes de tradução).

# 📋 Motivo

O projeto foi criado com a ideia de poder acessar os meus próprios arquivos do meu NAS em qualquer protocolo de rede sem ter que pagar 20 dólares — e como uma experiência de performance em Rust.

# 💻 Como iniciar

### Requisitos

**Hardware**

- Um headset **Meta Quest 3** ou **Quest 3s** com modo desenvolvedor habilitado ([como habilitar](https://developers.meta.com/horizon/documentation/native/android/mobile-device-setup/)). O app tem como alvo apenas `arm64-v8a` e exige head tracking 6DoF.

**Toolchain**

| Ferramenta                                                                                  | Versão                                                                                 | Download                    |
| ------------------------------------------------------------------------------------------- | -------------------------------------------------------------------------------------- | --------------------------- |
| [Git](https://git-scm.com/downloads)                                                        | qualquer                                                                               | git-scm.com                 |
| [JDK (Temurin)](https://adoptium.net/temurin/releases/?version=17)                          | **17**                                                                                 | adoptium.net                |
| [Android SDK Platform](https://developer.android.com/studio)                                | **API 37** (`compileSdk 37`, `targetSdk 34`, `minSdk 26`)                              | developer.android.com       |
| [Android NDK](https://developer.android.com/ndk/downloads)                                  | **26.3.11579264**                                                                      | developer.android.com       |
| [CMake](https://cmake.org/download/)                                                        | **3.22.1**                                                                             | cmake.org                   |
| [Rust (rustup)](https://rustup.rs/)                                                         | stable _(apenas execução local — opcional no modo Docker)_                             | rustup.rs                   |
| [cargo-ndk](https://github.com/bbqsrc/cargo-ndk)                                            | mais recente _(apenas execução local — opcional no modo Docker)_                       | github.com/bbqsrc/cargo-ndk |
| [Android Platform Tools (adb)](https://developer.android.com/tools/releases/platform-tools) | mais recente                                                                           | developer.android.com       |
| [Docker + Compose](https://docs.docker.com/get-docker/)                                     | _opção Docker_ (container de build Rust/FFmpeg) e testes de integração de rede         | docs.docker.com             |

> **O Gradle não está nessa lista de propósito** — o repositório já traz o Gradle Wrapper (`9.9.3`, AGP `9.5.3`), então o `./gradlew` cuida disso pra você.

**Meta OpenXR SDK**

O `./scripts/setup-deps.sh` baixa o último [release público do Meta OpenXR SDK no GitHub](https://github.com/meta-quest/Meta-OpenXR-SDK/releases) para `sdk/meta-openxr-sdk/` se ele ainda não estiver presente. Essa pasta é ignorada pelo git; cada máquina precisa da sua própria cópia.

### Instalação

1. Clone o repositório do projeto:

```sh
git clone https://github.com/BGLuis/tucaVR.git
```

2. Navegue até o diretório do projeto:

```sh
cd tucaVR
```

3. Prepare as dependências externas (clona o `ffmpeg-android-maker` e baixa o SDK da Meta se ele não estiver presente):

```sh
./scripts/setup-deps.sh
```

4. Compile o FFmpeg para `arm64-v8a` (só uma vez, necessário apenas para compilação local do Rust no host — o modo Docker compila o FFmpeg dentro da própria imagem):

```sh
cd ffmpeg-android-maker
export ANDROID_SDK_HOME=$ANDROID_HOME
export ANDROID_NDK_HOME=$ANDROID_HOME/ndk/26.3.11579264
./ffmpeg-android-maker.sh --target-abis=arm64-v8a --android-api-level=26
cd ..
```

#### Método A — build unificado (recomendado)

O script unificado roda o Gradle, cuja task `buildRust` (`scripts/build-rust.sh`) cross-compila o Rust e copia os `.so` resultantes para `jniLibs` antes da compilação nativa em C++ e da montagem do APK:

```sh
./scripts/build.sh          # Rust + C++ + Gradle
# ou, equivalentemente:
make build                  # o mesmo que scripts/build.sh
make docker-build           # build completo em container (sem toolchain no host)
make deploy                 # build + adb install + launch no headset conectado
```

O APK sai em `app/build/outputs/apk/debug/app-debug.apk`.

#### Método B — passo a passo (manual)

O Gradle executa a task `buildRust` (`scripts/build-rust.sh`) automaticamente ao compilar o app no Android Studio ou pelo terminal.

O sistema de build escolhe automaticamente entre **Docker** e **Host Machine**:

- **Modo Docker (padrão se a toolchain Rust não estiver no host):** não exige instalação do Rust, `cargo-ndk` ou `ffmpeg-android-maker` no host — apenas o Docker (ou Podman) rodando.
- **Modo Host Machine:** para compilar nativamente na sua máquina host sem Docker, instale:
  1. Rust com target `aarch64-linux-android` (`rustup target add aarch64-linux-android`).
  2. `cargo-ndk` (`cargo install cargo-ndk`).
  3. Android NDK 26.3 (`26.3.11579264`).
  4. Bibliotecas do FFmpeg em `ffmpeg-android-maker` (passos 3 e 4 acima).
- **Forçar modo específico:** use `-PrustBuildMode=docker`, `-PrustBuildMode=host` ou `-PrustBuildMode=skip` na linha de comando ou em `gradle.properties`, ou exporte `RUST_BUILD_MODE`.

Para compilar pelo terminal:

```sh
./gradlew assembleDebug
```

Instale no headset:

```sh
adb install -r app/build/outputs/apk/debug/app-debug.apk
```

> Para compilar usando o backend de fallback OpenGL ES congelado em vez do Vulkan:
>
> ```sh
> ./gradlew assembleDebug -PvrplayerGraphicsApi=GLES
> ```

#### Variáveis de ambiente do build

O `scripts/build-rust.sh` já define todas elas; você só precisa configurá-las manualmente se for rodar o build do Rust na mão:

| Variável                   | Para que serve                                            | Padrão usado pelo script                                    |
| -------------------------- | --------------------------------------------------------- | ----------------------------------------------------------- |
| `ANDROID_NDK_HOME`         | Caminho do NDK 26.3.11579264                              | `$ANDROID_HOME/ndk/26.3.11579264`                           |
| `ANDROID_NDK_ROOT`         | Mesmo caminho — algumas ferramentas leem esta             | espelha `ANDROID_NDK_HOME`                                  |
| `PKG_CONFIG_ALLOW_CROSS`   | Permite ao `pkg-config` resolver o FFmpeg cross-compilado | `1`                                                         |
| `PKG_CONFIG_PATH`          | Onde ficam os `.pc` do FFmpeg cross-compilado             | `ffmpeg-android-maker/build/ffmpeg/arm64-v8a/lib/pkgconfig` |
| `BINDGEN_EXTRA_CLANG_ARGS` | Include paths e sysroot para os bindings do FFmpeg        | sysroot do NDK + headers do FFmpeg                          |

# 🧪 Testes

`rust/core`, `rust/audio` e `rust/bridge` **não compilam num host normal** — eles puxam `ndk-sys`/`oboe-sys`, que esperam a toolchain do NDK Android. É por isso que a lógica pura (sincronia A/V, matemática de resample, detecção de formato, clamps de reprodução) fica na crate `media-logic` sem dependências, e os clientes de protocolo em Rust puro ficam em `protocols`. Veja [`docs/TESTING-PLAN.md`](docs/TESTING-PLAN.md) para a estratégia completa.

```sh
# Roda todas as suítes de testes no host (Rust + C++ host + Kotlin JVM + assets de marca)
make test

# Ou execute verificações individuais:
cd rust && cargo test -p protocols -p media-logic
cd rust && cargo clippy -p protocols -p media-logic --all-targets --all-features -- -D warnings
./scripts/test-native-host.sh
./scripts/test-brand-transition.sh --skip-gradle
./gradlew testDebugUnitTest ktlintCheck :app:lintDebug
```

Os testes de integração dos protocolos de rede rodam contra servidores SMB/HTTP/HTTPS/FTP/SFTP/WebDAV reais (mais fixtures DASH geradas) em Docker — sem precisar de headset:

```sh
./scripts/test-network-protocols.sh          # sobe os containers, roda e derruba
./scripts/test-network-protocols.sh --keep   # deixa os containers de pé para debug
```

Tudo que depende de renderização OpenXR real, haptics dos controles ou decode por hardware no `MediaCodec` **não tem cobertura automatizada** e precisa ser verificado num Quest 3 físico. Para o HUD de debug no dispositivo, forçar modos de tela via `adb` e usar as validation layers opcionais do Vulkan, veja [`docs/DEBUGGING.md`](docs/DEBUGGING.md).

# 🔒 Privacidade

O tucaVR não tem analytics nem rastreamento e não envia nada ao desenvolvedor. Veja a [Política de Privacidade](docs/PRIVACY.md) e a [Política de Segurança](SECURITY.md) (em inglês).

# 🤝 Contribuidores

Contribuições são bem-vindas — comece pelo [`CONTRIBUTING.md`](CONTRIBUTING.md) e pelo [`CODE_OF_CONDUCT.md`](CODE_OF_CONDUCT.md).

<a href="https://github.com/BGLuis/tucaVR/graphs/contributors">
  <picture><source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/contributors/BGLuis/tucaVR.svg?title=false&preset=transparent&border=false&mode=dark" /><img alt="Contribuidores" src="https://shieldcn.dev/contributors/BGLuis/tucaVR.svg?title=false&preset=transparent&border=false&mode=light" /></picture>
</a>

# 📄 Licença

Distribuído sob a [Licença MIT](LICENSE).
