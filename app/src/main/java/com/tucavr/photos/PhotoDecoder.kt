package com.tucavr.photos

import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.graphics.ColorSpace
import android.graphics.Matrix
import androidx.exifinterface.media.ExifInterface
import java.io.ByteArrayInputStream
import java.io.File
import java.io.InputStream

/**
 * Representação de uma foto decodificada pronta para consumo em VR e renderização (T8.2).
 */
data class DecodedPhoto(
    val bitmap: Bitmap,
    val width: Int,
    val height: Int,
    val originalWidth: Int,
    val originalHeight: Int,
    val format: PhotoFormat,
) {
    val isDownscaled: Boolean
        get() = PhotoDecoder.isDownscaled(originalWidth, originalHeight, width, height)
}

/**
 * Image decoder for the VR viewer of 360° and 3D photos (T8.2).
 * Subsamples images beyond [MAX_TEXTURE_WIDTH] x [MAX_TEXTURE_HEIGHT] or [MAX_TEXTURE_PIXELS],
 * and normalizes the rotation from the EXIF tags.
 */
object PhotoDecoder {
    const val MAX_TEXTURE_WIDTH = 8192
    const val MAX_TEXTURE_HEIGHT = 8192

    /**
     * The Bitmap's pixels live in the native heap (API 26+) and reach the renderer through JNI without a Java-heap
     * copy, so the 256 MiB heap growth limit of a Quest 3 does not bound them. Each RGBA copy of an 8192x8192 still
     * is 256 MiB: the Bitmap, the native buffer and the Vulkan staging buffer.
     */
    const val MAX_TEXTURE_PIXELS = 8192L * 8192L

    /**
     * Power-of-two inSampleSize that brings the image within [maxWidth] x [maxHeight] and [maxPixels].
     * Pure function, testable directly on the JVM.
     */
    fun calculateInSampleSize(
        width: Int,
        height: Int,
        maxWidth: Int = MAX_TEXTURE_WIDTH,
        maxHeight: Int = MAX_TEXTURE_HEIGHT,
        maxPixels: Long = MAX_TEXTURE_PIXELS,
    ): Int {
        if (width <= 0 || height <= 0) return 1
        if (width <= maxWidth && height <= maxHeight && width.toLong() * height <= maxPixels) return 1

        var inSampleSize = 1
        val halfWidth = width / 2
        val halfHeight = height / 2

        while ((halfWidth / inSampleSize) >= maxWidth || (halfHeight / inSampleSize) >= maxHeight ||
            (width / inSampleSize) > maxWidth || (height / inSampleSize) > maxHeight ||
            (width / inSampleSize).toLong() * (height / inSampleSize) > maxPixels
        ) {
            inSampleSize *= 2
        }

        return inSampleSize
    }

    /**
     * Whether the decode reduced the photo. The decoded size is after the EXIF rotation and the stored size before
     * it, so the pixel counts are compared: a 90° rotation swaps the axes but keeps the count.
     */
    fun isDownscaled(
        storedWidth: Int,
        storedHeight: Int,
        decodedWidth: Int,
        decodedHeight: Int,
    ): Boolean = decodedWidth.toLong() * decodedHeight < storedWidth.toLong() * storedHeight

    /**
     * Converte a orientação EXIF em graus de rotação (0°, 90°, 180°, 270°).
     * Função pura, testável diretamente na JVM.
     */
    fun getRotationDegrees(orientation: Int): Float {
        return when (orientation) {
            ExifInterface.ORIENTATION_ROTATE_90 -> 90f
            ExifInterface.ORIENTATION_ROTATE_180 -> 180f
            ExifInterface.ORIENTATION_ROTATE_270 -> 270f
            else -> 0f
        }
    }

    /**
     * Lê a orientação EXIF de um arquivo local.
     */
    fun readExifOrientation(filePath: String): Int {
        return try {
            val exif = ExifInterface(filePath)
            exif.getAttributeInt(ExifInterface.TAG_ORIENTATION, ExifInterface.ORIENTATION_NORMAL)
        } catch (_: Throwable) {
            ExifInterface.ORIENTATION_NORMAL
        }
    }

    /**
     * Lê a orientação EXIF de um stream de bytes.
     */
    fun readExifOrientation(inputStream: InputStream): Int {
        return try {
            val exif = ExifInterface(inputStream)
            exif.getAttributeInt(ExifInterface.TAG_ORIENTATION, ExifInterface.ORIENTATION_NORMAL)
        } catch (_: Throwable) {
            ExifInterface.ORIENTATION_NORMAL
        }
    }

    /**
     * Decodifica uma imagem a partir de um arquivo local, aplicando limite seguro de resolução
     * e rotação EXIF.
     */
    fun decodePhoto(filePath: String): DecodedPhoto? {
        val file = File(filePath)
        if (!file.exists() || !file.canRead()) return null

        // 1. Obter dimensões originais sem carregar os pixels em memória
        val boundsOptions =
            BitmapFactory.Options().apply {
                inJustDecodeBounds = true
            }
        BitmapFactory.decodeFile(filePath, boundsOptions)
        val origW = boundsOptions.outWidth
        val origH = boundsOptions.outHeight
        if (origW <= 0 || origH <= 0) return null

        // 2. Metadados e formato
        val orientation = readExifOrientation(filePath)
        val degrees = getRotationDegrees(orientation)
        val format = PhotoFormatDetector.detectFromPath(filePath, origW, origH)

        // Se a foto tiver rotação de 90° ou 270°, as dimensões se invertem no display
        val effectiveW = if (degrees == 90f || degrees == 270f) origH else origW
        val effectiveH = if (degrees == 90f || degrees == 270f) origW else origH

        // 3. Calcular inSampleSize seguro
        val sampleSize = calculateInSampleSize(effectiveW, effectiveH, MAX_TEXTURE_WIDTH, MAX_TEXTURE_HEIGHT)

        // 4. Decodificação completa com subsample
        // Native uploads the pixels as sRGB. With no preferred colour space BitmapFactory keeps the image's own, so a
        // Display P3 photo would reach native as P3 values; with sRGB the codec converts them while decoding
        // (SkAndroidCodec::computeOutputColorSpace returns the preferred space).
        val decodeOptions =
            BitmapFactory.Options().apply {
                inSampleSize = sampleSize
                inPreferredConfig = Bitmap.Config.ARGB_8888
                inPreferredColorSpace = ColorSpace.get(ColorSpace.Named.SRGB)
            }
        val rawBitmap = toArgb8888(BitmapFactory.decodeFile(filePath, decodeOptions) ?: return null) ?: return null

        // 5. Aplicar rotação EXIF se necessário
        val finalBitmap =
            if (degrees != 0f) {
                val matrix = Matrix().apply { postRotate(degrees) }
                val rotated = Bitmap.createBitmap(rawBitmap, 0, 0, rawBitmap.width, rawBitmap.height, matrix, true)
                if (rotated != rawBitmap) {
                    rawBitmap.recycle()
                }
                rotated
            } else {
                rawBitmap
            }

        return DecodedPhoto(
            bitmap = finalBitmap,
            width = finalBitmap.width,
            height = finalBitmap.height,
            originalWidth = origW,
            originalHeight = origH,
            format = format,
        )
    }

    /**
     * Decodifica uma imagem a partir de um array de bytes (ex: baixado de rede SMB/FTP/SFTP/HTTP).
     */
    fun decodePhoto(
        bytes: ByteArray,
        filename: String = "",
    ): DecodedPhoto? {
        if (bytes.isEmpty()) return null

        val boundsOptions =
            BitmapFactory.Options().apply {
                inJustDecodeBounds = true
            }
        BitmapFactory.decodeByteArray(bytes, 0, bytes.size, boundsOptions)
        val origW = boundsOptions.outWidth
        val origH = boundsOptions.outHeight
        if (origW <= 0 || origH <= 0) return null

        val orientation = readExifOrientation(ByteArrayInputStream(bytes))
        val degrees = getRotationDegrees(orientation)
        val format = PhotoFormatDetector.detectFormat(origW, origH, null, filename)

        val effectiveW = if (degrees == 90f || degrees == 270f) origH else origW
        val effectiveH = if (degrees == 90f || degrees == 270f) origW else origH

        val sampleSize = calculateInSampleSize(effectiveW, effectiveH, MAX_TEXTURE_WIDTH, MAX_TEXTURE_HEIGHT)
        // sRGB for the same reason as in decodePhoto(filePath).
        val decodeOptions =
            BitmapFactory.Options().apply {
                inSampleSize = sampleSize
                inPreferredConfig = Bitmap.Config.ARGB_8888
                inPreferredColorSpace = ColorSpace.get(ColorSpace.Named.SRGB)
            }
        val rawBitmap =
            toArgb8888(BitmapFactory.decodeByteArray(bytes, 0, bytes.size, decodeOptions) ?: return null) ?: return null

        val finalBitmap =
            if (degrees != 0f) {
                val matrix = Matrix().apply { postRotate(degrees) }
                val rotated = Bitmap.createBitmap(rawBitmap, 0, 0, rawBitmap.width, rawBitmap.height, matrix, true)
                if (rotated != rawBitmap) {
                    rawBitmap.recycle()
                }
                rotated
            } else {
                rawBitmap
            }

        return DecodedPhoto(
            bitmap = finalBitmap,
            width = finalBitmap.width,
            height = finalBitmap.height,
            originalWidth = origW,
            originalHeight = origH,
            format = format,
        )
    }

    /**
     * The native photo loader takes RGBA_8888 only, but BitmapFactory does not honour an ARGB_8888 request for a
     * high-precision source: Skia's SkAndroidCodec::computeOutputColorType decodes a 16-bit PNG as RGBA_F16 (and a
     * 10-bit image as RGBA_1010102) whatever the preferred config. Returns null when the copy cannot be allocated.
     */
    private fun toArgb8888(bitmap: Bitmap): Bitmap? {
        if (bitmap.config == Bitmap.Config.ARGB_8888) return bitmap
        val converted = bitmap.copy(Bitmap.Config.ARGB_8888, false)
        bitmap.recycle()
        return converted
    }

    /**
     * Gera miniatura dimensionada para a biblioteca de arquivos (T8.6).
     */
    fun decodeThumbnail(
        filePath: String,
        targetWidth: Int = 512,
        targetHeight: Int = 288,
    ): Bitmap? {
        val file = File(filePath)
        if (!file.exists() || !file.canRead()) return null

        val boundsOptions = BitmapFactory.Options().apply { inJustDecodeBounds = true }
        BitmapFactory.decodeFile(filePath, boundsOptions)
        val origW = boundsOptions.outWidth
        val origH = boundsOptions.outHeight
        if (origW <= 0 || origH <= 0) return null

        val orientation = readExifOrientation(filePath)
        val degrees = getRotationDegrees(orientation)
        val effectiveW = if (degrees == 90f || degrees == 270f) origH else origW
        val effectiveH = if (degrees == 90f || degrees == 270f) origW else origH

        val sampleSize = calculateInSampleSize(effectiveW, effectiveH, targetWidth * 2, targetHeight * 2)
        val decodeOptions =
            BitmapFactory.Options().apply {
                inSampleSize = sampleSize
                inPreferredConfig = Bitmap.Config.ARGB_8888
            }
        val sampled = BitmapFactory.decodeFile(filePath, decodeOptions) ?: return null
        if (degrees == 0f && sampled.width == targetWidth && sampled.height == targetHeight) return sampled

        // Rotate and scale in one transform: a single copy of the sampled image instead of two.
        val rotatedW = if (degrees == 90f || degrees == 270f) sampled.height else sampled.width
        val rotatedH = if (degrees == 90f || degrees == 270f) sampled.width else sampled.height
        val matrix =
            Matrix().apply {
                postRotate(degrees)
                postScale(targetWidth.toFloat() / rotatedW, targetHeight.toFloat() / rotatedH)
            }
        val thumbnail = Bitmap.createBitmap(sampled, 0, 0, sampled.width, sampled.height, matrix, true)
        if (thumbnail != sampled) sampled.recycle()
        return thumbnail
    }
}
