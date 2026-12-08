function readViewport() {
  let info = {}
  try {
    info = (wx.getWindowInfo ? wx.getWindowInfo() : wx.getSystemInfoSync()) || {}
  } catch (e) {}
  const windowWidth = Number(info.windowWidth) || 390
  const windowHeight = Number(info.windowHeight) || 844
  const screenTop = Math.max(0, Number(info.screenTop) || 0)
  const statusBarHeight = Math.max(0, (info.statusBarHeight ?? 20) - screenTop)
  const safeEdge = info.safeArea?.bottom
  const safeBottom = Number.isFinite(safeEdge) && safeEdge > screenTop
    ? Math.max(0, Math.round(screenTop + windowHeight - safeEdge))
    : 0
  let menuBottom = statusBarHeight + 46
  try {
    const menu = wx.getMenuButtonBoundingClientRect()
    if (menu.bottom > screenTop && menu.bottom < screenTop + windowHeight) {
      menuBottom = menu.bottom - screenTop
    }
  } catch (e) {}
  return { windowWidth, windowHeight, statusBarHeight, menuBottom, safeBottom }
}

module.exports = { readViewport }
