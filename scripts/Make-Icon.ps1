# Rebuild the checked-in Pip icon offline on Windows.
using namespace System.IO
using namespace System.Windows.Media
using namespace System.Windows.Media.Imaging

$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName PresentationCore
$res = (Resolve-Path (Join-Path $PSScriptRoot '..\res')).Path
$sizes = 16, 20, 24, 32, 48, 256

function Get-TrayPixels {
    # Sample centers using SVG's nonzero fill rule, in document paint order.
    [xml]$svg = Get-Content -LiteralPath "$res\VisPick-16.svg" -Raw -Encoding UTF8
    $pixels = [byte[]]::new(16 * 16 * 4)
    $painted = 0
    foreach ($path in $svg.svg.path) {
        $geometry = [Geometry]::Parse('F1 ' + $path.d)
        $color = [ColorConverter]::ConvertFromString($path.fill)
        for ($y = 0; $y -lt 16; ++$y) {
            for ($x = 0; $x -lt 16; ++$x) {
                if ($geometry.FillContains([Windows.Point]::new($x + 0.5, $y + 0.5))) {
                    $i = ($y * 16 + $x) * 4
                    if (!$pixels[$i + 3]) { ++$painted }
                    $pixels[$i] = $color.B
                    $pixels[$i + 1] = $color.G
                    $pixels[$i + 2] = $color.R
                    $pixels[$i + 3] = 255
                }
            }
        }
    }
    if ($painted -ne 146) { throw "Expected 146 painted tray pixels, got $painted" }
    return ,$pixels
}

function Get-PipImages($work) {
    $edge = @("${env:ProgramFiles(x86)}\Microsoft\Edge\Application\msedge.exe",
              "$env:ProgramFiles\Microsoft\Edge\Application\msedge.exe") |
        Where-Object { Test-Path -LiteralPath $_ } | Select-Object -First 1
    if (!$edge) { throw 'Microsoft Edge is required to render VisPick-256.svg' }

    $svg = [Convert]::ToBase64String([File]::ReadAllBytes("$res\VisPick-256.svg"))
    $html = @"
<!doctype html><meta charset="utf-8">
<meta http-equiv="Content-Security-Policy" content="default-src 'none'; img-src data:; script-src 'unsafe-inline'">
<body><script>
function resize(source, size) {
    const canvas = document.createElement('canvas');
    canvas.width = canvas.height = size;
    const ctx = canvas.getContext('2d');
    ctx.imageSmoothingQuality = 'high';
    ctx.drawImage(source, 0, 0, size, size);
    return canvas;
}
const image = new Image();
image.onload = () => {
    const master = resize(image, 1024);
    const frames = {};
    for (const size of [20, 24, 32, 48, 256]) {
        let source = master;
        while (source.width > 2 * size) source = resize(source, source.width / 2);
        frames[size] = resize(source, size).toDataURL('image/png').split(',')[1];
    }
    document.body.textContent = JSON.stringify(frames);
};
image.src = 'data:image/svg+xml;base64,$svg';
</script>
"@
    [File]::WriteAllText("$work\render.html", $html)
    $page = ([uri]"$work\render.html").AbsoluteUri
    $flags = @('--headless=new', '--disable-gpu', '--no-first-run', '--disable-extensions',
        '--disable-background-networking', '--disable-component-update', '--disable-sync',
        '--host-resolver-rules="MAP * ~NOTFOUND"', '--force-color-profile=srgb',
        "--user-data-dir=""$work\profile""", '--dump-dom', """$page""")
    $process = Start-Process -FilePath $edge -ArgumentList $flags -Wait -PassThru -WindowStyle Hidden `
        -RedirectStandardOutput "$work\dom.txt" -RedirectStandardError "$work\edge.log"
    $dom = [File]::ReadAllText("$work\dom.txt")
    if ($process.ExitCode -ne 0 -or $dom -notmatch '<body>(\{[^<]+\})</body>') {
        throw "Edge failed to render Pip: $([File]::ReadAllText("$work\edge.log"))"
    }
    $frames = $Matches[1] | ConvertFrom-Json
    $images = @{}
    foreach ($size in $sizes[1..5]) {
        $images[$size] = [Convert]::FromBase64String($frames."$size")
    }

    # Optional lossless compression. Skip the Microsoft Store execution alias.
    $python = Get-Command python.exe -CommandType Application -All -ErrorAction SilentlyContinue |
        Where-Object { $_.Source -notlike '*\WindowsApps\*' } | Select-Object -First 1
    if ($python) {
        $png = "$work\256.png"
        [File]::WriteAllBytes($png, $images[256])
        $hasPillow = & $python.Source -B -c "import importlib.util; print(int(importlib.util.find_spec('PIL') is not None))"
        if ($hasPillow -eq '1') {
            & $python.Source -B -c "import sys; from PIL import Image; p=sys.argv[1]; Image.open(p).copy().save(p,optimize=True)" $png
            if ($LASTEXITCODE -ne 0) { throw 'Pillow PNG optimization failed' }
            $images[256] = [File]::ReadAllBytes($png)
        }
    }
    return $images
}

function Get-BgraPixels($frame, $size) {
    if ($frame.PixelWidth -ne $size -or $frame.PixelHeight -ne $size) { throw "Expected $size px" }
    $bitmap = [FormatConvertedBitmap]::new($frame, [PixelFormats]::Bgra32, $null, 0)
    $pixels = [byte[]]::new($size * $size * 4)
    $bitmap.CopyPixels($pixels, $size * 4, 0)
    return ,$pixels
}

function New-IconDib($pixels, $size) {
    $stride = 4 * $size
    $maskStride = 4 * [int][Math]::Ceiling($size / 32)
    $mask = [byte[]]::new($maskStride * $size)
    $stream = [MemoryStream]::new()
    $writer = [BinaryWriter]::new($stream)
    try {
        $writer.Write(40)
        $writer.Write($size)
        $writer.Write(2 * $size) # XOR and AND planes
        $writer.Write([uint16]1)
        $writer.Write([uint16]32)
        $writer.Write(0)
        $writer.Write($pixels.Length)
        $writer.Write([byte[]]::new(16))
        for ($row = 0; $row -lt $size; ++$row) {
            $start = ($size - 1 - $row) * $stride
            for ($x = 0; $x -lt $size; ++$x) {
                $i = $start + 4 * $x
                if ($pixels[$i + 3] -eq 0) {
                    [Array]::Clear($pixels, $i, 4)
                    $j = $row * $maskStride + ($x -shr 3)
                    $mask[$j] = $mask[$j] -bor (128 -shr ($x % 8))
                }
            }
            $writer.Write($pixels, $start, $stride)
        }
        $writer.Write($mask)
        return ,$stream.ToArray()
    } finally { $writer.Dispose() }
}

function Write-PipIcon($file, $images) {
    $writer = [BinaryWriter]::new([File]::Create($file))
    try {
        $writer.Write([uint16]0)
        $writer.Write([uint16]1)
        $writer.Write([uint16]$sizes.Count)
        $offset = 6 + 16 * $sizes.Count
        foreach ($size in $sizes) {
            $writer.Write([byte]($size % 256))
            $writer.Write([byte]($size % 256))
            $writer.Write([uint16]0)
            $writer.Write([uint16]1)
            $writer.Write([uint16]32)
            $writer.Write($images[$size].Length)
            $writer.Write($offset)
            $offset += $images[$size].Length
        }
        foreach ($size in $sizes) { $writer.Write($images[$size]) }
    } finally { $writer.Dispose() }
}

function Test-PipIcon($file, $expected) {
    $stream = [File]::OpenRead($file)
    try {
        if ($stream.Length -gt 95000) { throw 'ICO exceeds 95000 bytes. Install Pillow to optimize PNG.' }
        $decoder = [IconBitmapDecoder]::new($stream, 'PreservePixelFormat', 'OnLoad')
        if ($decoder.Frames.Count -ne $sizes.Count) { throw 'Missing ICO frames' }
        foreach ($frame in $decoder.Frames) {
            $size = $frame.PixelWidth
            $actual = Get-BgraPixels $frame $size
            if ($actual[3] -or $actual[-1] -or !$actual[4 * (($size / 2) * ($size + 1)) + 3]) {
                throw "Invalid transparency at $size px"
            }
            if ($size -eq 256) {
                $eye = 4 * (78 * 256 + 137)
                $gold = 4 * (138 * 256 + 218)
                if ([BitConverter]::ToUInt32($actual, $eye) -ne [uint32]::MaxValue -or
                    $actual[$gold] -ge 120 -or $actual[$gold + 1] -le 170 -or
                    $actual[$gold + 2] -le 220 -or $actual[$gold + 3] -le 230) {
                    throw 'Missing eye highlight or golden pixel'
                }
            }
            if (!$expected.ContainsKey($size) -or
                ![Linq.Enumerable]::SequenceEqual($actual, $expected[$size])) {
                throw "WIC pixel mismatch at $size px"
            }
            $expected.Remove($size)
        }
    } finally { $stream.Dispose() }
}

$work = Join-Path $res ("pip-" + [guid]::NewGuid().ToString('N'))
$target = "$res\VisPick.ico"
try {
    [void][Directory]::CreateDirectory($work)
    $images = Get-PipImages $work
    $expected = @{ 16 = Get-TrayPixels }
    foreach ($size in $sizes) {
        if ($size -ne 16) {
            $stream = [MemoryStream]::new($images[$size])
            try {
                $png = [PngBitmapDecoder]::new($stream, 'PreservePixelFormat', 'OnLoad')
                $expected[$size] = Get-BgraPixels $png.Frames[0] $size
            } finally { $stream.Dispose() }
        }
        if ($size -lt 256) { $images[$size] = New-IconDib $expected[$size] $size }
    }
    $file = "$work\VisPick.ico"
    Write-PipIcon $file $images
    Test-PipIcon $file $expected
    if ([File]::Exists($target)) { [File]::Replace($file, $target, [NullString]::Value) }
    else { [File]::Move($file, $target) }
    Get-FileHash -LiteralPath $target -Algorithm SHA256
} finally {
    if ([Directory]::Exists($work)) { Remove-Item -LiteralPath $work -Recurse -Force }
}
