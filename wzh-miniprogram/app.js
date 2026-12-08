const store = require('./services/store')

App({
  globalData: {
    theme: null,
    toy: 'crawlPanda',
    ble: null,
    mock: false,
    lastStatus: null
  },

  onLaunch() {
    this.globalData.theme = store.getTheme()
    this.globalData.toy = store.getToy()
  },

  onHide() {
    const { ble, mock } = this.globalData
    if (ble && !mock && this.filePickerClient !== ble) this.releaseBle(ble).catch(() => {})
  },

  setBle(client, mock) {
    this.globalData.ble = client
    this.globalData.mock = !!mock
  },

  async releaseBle(client) {
    if (client === this.globalData.ble) {
      this.globalData.ble = null
      this.globalData.mock = false
      this.globalData.lastStatus = null
    }
    if (client === this.filePickerClient) this.filePickerClient = null
    if (client) await client.close()
  }
})
