# Publishing packs with CentralisedMC

## Prepare and publish

1. Create or select a local instance. Set its Minecraft and Fabric Loader versions, install the mods and their dependencies, and test it against a server with the matching setup.
2. Open **Edit → Export Preview** (**Изменить → Предпросмотр экспорта**). Set the server name and address, recommended RAM, and login mode. **Только имя игрока** means a launcher account is optional. The server still controls who can join, so use the mode that matches its authentication setup.
3. Select the config files to share and click **Refresh Preview**. The preview also includes shader, resource, and legacy texture pack ZIPs with verified download metadata. If a ZIP is marked **Needs review**, reinstall it through the launcher’s Modrinth or CurseForge downloader, or move it out of the draft. For a CurseForge download, the player’s launcher needs a working CurseForge API key. Remove private information from included configs before publishing.
4. In **Publishing Credentials** (**Данные для публикации…**), save a fine-grained GitHub token for `UnitDuck/CentralisedMC-Packs` with **Contents** read and write access. Keep the token and recovery keys private.
5. Click **Publish update** (**Опубликовать обновление…**), add a short changelog, and confirm. Leave the pack ID blank for the first publish. Use the same admin instance for later updates so it keeps the existing pack identity.
6. When the launcher confirms the publish, use **Copy invite** and send the code privately to players. The same code works for later updates unless you rotate it.

## Coordinate server changes

Tell players when to close Minecraft and when the server is ready. Before changing server mods or the Minecraft version, stop the server and make a separate backup of the world and server configs. Test the new versions together before telling everyone to click **Launch**. The launcher updates player instances. Apply the matching changes to the server separately.

## Replace a leaked invite

In **Publish update**, select **Replace the invite for future updates**, publish, and send the new code privately. Ask existing players to check the new code and choose **Reconnect existing instance**. Rotation protects future releases. People who already copied the old release can still have those files.

## Restore the working backup

1. After testing a published revision on the server, open **Pack history** (**История сборки…**) and click **Mark working** (**Отметить как рабочую**). The launcher saves the encrypted backup in the admin instance’s `pack-history` folder. Keep the corresponding recovery keys available.
2. If an update breaks, use **Open backup instance** to inspect the working pack in a separate local instance.
3. If the server changed too, restore the matching server mods and configs. If the world was opened in a newer Minecraft version, verify a compatible backup on a separate test copy before bringing the server back.
4. Choose **Restore backup for everyone** (**Восстановить резервную копию для всех**). This publishes the working pack as a new revision under the active invite. Tell players when the server is ready and ask them to click **Launch**. The pack restore leaves Minecraft worlds as they are.
