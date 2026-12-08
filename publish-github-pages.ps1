# Publish simple-audio-chat to GitHub and enable GitHub Pages (/docs on main)
$ErrorActionPreference = "Continue"

$repoName = "simple-audio-chat"
$rawUser = gh api user --jq .login
if ($LASTEXITCODE -ne 0 -or [string]::IsNullOrWhiteSpace($rawUser)) {
    Write-Error "Not authenticated with GitHub CLI. Run 'gh auth login' first."
    exit 1
}
$user = $rawUser.Trim()

Write-Host "Authenticated as $user" -ForegroundColor Green

# Check if repo already exists (without letting stderr abort PowerShell 5.1)
$null = & cmd /c "gh repo view $user/$repoName >nul 2>&1"
$exists = ($LASTEXITCODE -eq 0)

if (-not $exists) {
    Write-Host "Creating public repo $user/$repoName and pushing main..." -ForegroundColor Cyan
    gh repo create $repoName --public --source=. --remote=origin --push `
        --description "Near-ultrasonic multi-user acoustic chat room (Windows standalone .exe + Android/Web PWA)"
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
} else {
    Write-Host "Repo $user/$repoName already exists; pushing main..." -ForegroundColor Cyan
    $remotes = git remote
    if (-not ($remotes -contains "origin")) {
        git remote add origin "https://github.com/$user/$repoName.git"
    }
    git push -u origin main
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}

Write-Host "Enabling GitHub Pages (branch: main, path: /docs)..." -ForegroundColor Cyan
$null = & cmd /c "gh api --method POST repos/$user/$repoName/pages -f source[branch]=main -f source[path]=/docs >nul 2>&1"
if ($LASTEXITCODE -ne 0) {
    gh api --method PUT "repos/$user/$repoName/pages" `
        -f "source[branch]=main" -f "source[path]=/docs" | Out-Null
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}

Write-Host ""
Write-Host "Published! Your Android / Web PWA will be live in ~1 minute at:" -ForegroundColor Green
Write-Host "  https://$user.github.io/$repoName/" -ForegroundColor Yellow
