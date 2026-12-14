use media_logic::crop::CropRect;
use media_logic::retire_ring::RetireRing;
use ndk::hardware_buffer::{HardwareBuffer, HardwareBufferUsage};
use ndk::media::image_reader::ImageFormat;
use ndk::media::image_reader::{AcquireResult, Image, ImageReader};
use ndk::native_window::NativeWindow;

/// Quadros de video mantidos vivos depois de substituidos: cobre os command
/// buffers em voo do render (kMaxFramesInFlight = 2 no C++), que ainda amostram
/// o buffer anterior. Ver media_logic::retire_ring.
const RETIRED_FRAMES: usize = 2;
/// Fila do ImageReader: 1 em uso + RETIRED_FRAMES aposentados + folga pro MediaCodec.
const READER_MAX_IMAGES: i32 = 6;

pub struct TextureOutput {
    pub reader: Option<ImageReader>,
    pub current_image: Option<Image>,
    pub current_buffer: Option<HardwareBuffer>,
    /// Visible area of `current_buffer`, validated against its size.
    pub current_crop: Option<CropRect>,
    retired: RetireRing<(Image, HardwareBuffer)>,
    // Debug (docs/DEBUGGING.md): conta frames REALMENTE apresentados aqui
    // (ImageReader adquiriu um buffer novo), na thread de decode —
    // independente de quantas vezes o C++ chama get_current_video_frame()
    // pra observar isso. Renomeado de "decoded" pra "apresentados" nesta
    // sessao (docs/NETWORK-IO-PERFORMANCE.md): so incrementa quando o
    // callback de sync decide RENDERIZAR o frame, entao nao mede o
    // throughput real do MediaCodec — pra isso ver HwDecoder::metrics()
    // (frames_output), que conta todo buffer de saida desenfileirado.
    pub frames_decoded: u64,
}

unsafe impl Send for TextureOutput {}
unsafe impl Sync for TextureOutput {}

impl TextureOutput {
    pub fn new() -> Self {
        Self {
            reader: None,
            current_image: None,
            current_buffer: None,
            current_crop: None,
            retired: RetireRing::new(RETIRED_FRAMES),
            frames_decoded: 0,
        }
    }

    pub fn allocate(&mut self, width: u32, height: u32) -> Result<(), String> {
        let usage = HardwareBufferUsage::GPU_SAMPLED_IMAGE;
        let reader = ImageReader::new_with_usage(
            width as i32,
            height as i32,
            ImageFormat::PRIVATE, // 34 = IMPLEMENTATION_DEFINED, best for surface texturing
            usage,
            READER_MAX_IMAGES,
        )
        .map_err(|e| format!("Failed to create ImageReader: {:?}", e))?;

        self.clear();
        self.reader = Some(reader);
        Ok(())
    }

    pub fn clear(&mut self) {
        self.current_buffer = None;
        self.current_crop = None;
        self.current_image = None;
        self.retired.clear();
    }

    pub fn get_window(&self) -> Option<NativeWindow> {
        self.reader.as_ref().and_then(|r| r.window().ok())
    }

    pub fn acquire_latest_buffer(&mut self) -> Option<&HardwareBuffer> {
        if let Some(reader) = &mut self.reader {
            match reader.acquire_latest_image() {
                Ok(AcquireResult::Image(image)) => {
                    match image.hardware_buffer() {
                        Ok(buffer) => {
                            // Log por frame removido nesta sessao
                            // (docs/NETWORK-IO-PERFORMANCE.md): disparava a
                            // ~30-60Hz, na thread de decode, dentro do mutex
                            // texture_output que o loop de render tambem
                            // disputa — custo real por frame por um log que
                            // ninguem lia.
                            let previous =
                                self.current_image.take().zip(self.current_buffer.take());
                            if let Some(previous) = previous {
                                self.retired.retire(previous);
                            }
                            self.current_crop = Some(visible_crop(&image, &buffer));
                            self.current_buffer = Some(buffer);
                            self.current_image = Some(image);
                            self.frames_decoded = self.frames_decoded.wrapping_add(1);
                        }
                        Err(e) => {
                            crate::log_error!("hardware_buffer error: {:?}", e);
                        }
                    }
                }
                Ok(AcquireResult::NoBufferAvailable) | Ok(AcquireResult::MaxImagesAcquired) => {
                    // Normal, no image ready yet or max images reached
                }
                Err(e) => {
                    crate::log_error!("acquire_latest_image error: {:?}", e);
                }
            }
        }
        self.current_buffer.as_ref()
    }
}

fn visible_crop(image: &Image, buffer: &HardwareBuffer) -> CropRect {
    let desc = buffer.describe();
    match image.crop_rect() {
        Ok(rect) => media_logic::crop::visible_rect(
            rect.left,
            rect.top,
            rect.right,
            rect.bottom,
            desc.width,
            desc.height,
        ),
        Err(_) => CropRect::full(desc.width, desc.height),
    }
}
